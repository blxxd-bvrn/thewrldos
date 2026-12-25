/* ATA/IDE hard disk driver (bus-master DMA or PIO, polled, LBA28 + LBA48) */
#include "kernel.h"
#include "disk.h"
#include "devmgr.h"

#define ATA_DATA 0
#define ATA_ERR 1
#define ATA_COUNT 2
#define ATA_LBA0 3
#define ATA_LBA1 4
#define ATA_LBA2 5
#define ATA_DRIVE 6
#define ATA_CMD 7
#define ST_ERR 0x01
#define ST_DRQ 0x08
#define ST_DF 0x20
#define ST_BSY 0x80


static inline void insw(uint16_t port, void *buf, uint32_t n) { __asm__ volatile("cld; rep insw" : "+D"(buf), "+c"(n) : "d"(port) : "memory"); }
static inline void outsw(uint16_t port, const void *buf, uint32_t n) { __asm__ volatile("cld; rep outsw" : "+S"(buf), "+c"(n) : "d"(port)); }

static void delay400(blkdev_t *d) { for (int i = 0; i < 4; i++) inb(d->ctl); }
/* waits are bounded by time, not by loop counts: on a VM every register read
 * is a slow exit to the hypervisor, so a fixed count can take minutes */
static int wait_ready_ms(uint16_t ctl, bool need_drq, uint32_t ms) {
    uint32_t t0 = timer_ticks();
    for (uint32_t i = 0;; i++) {
        uint8_t s = inb(ctl);
        if (s == 0xFF) return -1;
        if (!(s & ST_BSY)) {
            if (s & (ST_ERR | ST_DF)) return -2;
            if (!need_drq || (s & ST_DRQ)) return 0;
        }
        if ((i & 63) == 63) { boot_io_yield(); if (timer_ticks() - t0 > ms) return -3; }
    }
}
static int wait_ready(uint16_t io, uint16_t ctl, bool need_drq) { (void)io; return wait_ready_ms(ctl, need_drq, 5000); }

/* ---- channels and bus-master DMA ----
 * Every PCI IDE controller is used: a channel in compatibility mode sits at the
 * legacy ports (0x1F0/0x3F6, 0x170/0x376), one in PCI native mode (most SATA
 * controllers set to "IDE" in the BIOS, and many later PATA chipsets) at the
 * addresses in BARs 0-3. BAR 4 is the bus-master DMA block, 8 ports per channel. */
#define MAXCH 8
typedef struct { uint16_t io, ctl, bm; } channel_t;
static channel_t chans[MAXCH];
static int nchan;
static bool bmide;                        /* some channel has bus-master DMA */
static uint32_t *prdt[MAXCH];
static uint8_t *bounce;                   /* 64 KiB, never crosses a 64 KiB boundary */
static bool ide_match(const pci_dev_t *p) { return p->cls == 0x01 && p->sub == 0x01; }
DRIVER_PCI(drv_ide, "atapi", "IDE/ATA controllers (bus-master DMA or PIO)", DC_STORAGE, ide_match);
static void add_channel(uint16_t io, uint16_t ctl, uint16_t bm) {
    if (!io || nchan >= MAXCH) return;
    for (int i = 0; i < nchan; i++) if (chans[i].io == io) return;
    chans[nchan] = (channel_t){ io, ctl, bm };
    if (bm) { bmide = true; prdt[nchan] = kmalloc_aligned_low(16, 16); if (!prdt[nchan]) chans[nchan].bm = 0; }
    nchan++;
}
static void dma_setup(void) {
    pci_dev_t *devs; int n = pci_list(&devs);
    for (int i = 0; i < n; i++) {
        const pci_dev_t *pd = &devs[i];
        if (!ide_match(pd)) continue;
        uint32_t cmd = pci_cfg_read(pd->bus, pd->dev, pd->fn, 0x04);
        pci_cfg_write(pd->bus, pd->dev, pd->fn, 0x04, (cmd & 0xFFFF) | 0x05);    /* I/O + bus master */
        uint32_t bar4 = pci_cfg_read(pd->bus, pd->dev, pd->fn, 0x20);
        uint16_t bm = (bar4 & 1) ? (uint16_t)(bar4 & ~3u) : 0;
        for (int c = 0; c < 2; c++) {
            bool native = pd->prog & (c ? 0x04 : 0x01);
            uint16_t io = c ? 0x170 : 0x1F0, ctl = c ? 0x376 : 0x3F6;
            if (native) {
                uint32_t b0 = pci_cfg_read(pd->bus, pd->dev, pd->fn, (uint8_t)(0x10 + c * 8)), b1 = pci_cfg_read(pd->bus, pd->dev, pd->fn, (uint8_t)(0x14 + c * 8));
                if (!(b0 & 1) || !(b1 & 1)) continue;
                io = (uint16_t)(b0 & ~3u); ctl = (uint16_t)((b1 & ~3u) + 2);
            }
            add_channel(io, ctl, bm ? (uint16_t)(bm + c * 8) : 0);
        }
        char nm[96];
        snprintf(nm, sizeof nm, "%s IDE controller (%s%s)", (pd->prog & 0x05) == 0x05 ? "PCI native" : (pd->prog & 0x05) ? "Mixed-mode" : "Standard dual-channel",
                 bm ? "bus-master DMA" : "PIO", "");
        dev_claim(pd, &drv_ide, nm);
        klog("ata: %04x:%04x prog-if %02x, bus master %x", pd->vendor, pd->device, pd->prog, bm);
    }
    /* no PCI IDE controller: try the legacy ports anyway (PIO) */
    if (!nchan) { add_channel(0x1F0, 0x3F6, 0); add_channel(0x170, 0x376, 0); }
    if (bmide) bounce = kmalloc_aligned_low(65536, 65536);
    if (!bounce) { bmide = false; for (int i = 0; i < nchan; i++) chans[i].bm = 0; }
}
static bool dma_xfer(blkdev_t *d, uint32_t lba, uint32_t n, bool write) {
    uint16_t bm = chans[d->bus].bm, io = d->io;
    uint32_t *prd = prdt[d->bus];
    prd[0] = (uint32_t)(uintptr_t)bounce; prd[1] = 0x80000000u | ((n * 512) & 0xFFFF);   /* 0 means 64 KiB */
    outb(bm, 0);                                       /* stop */
    outb(bm + 2, inb(bm + 2) | 0x06);                  /* clear error + interrupt */
    outl(bm + 4, (uint32_t)(uintptr_t)prd);
    if (wait_ready_ms(d->ctl, false, 2000) < -1) return false;
    bool ext = d->lba48 && (lba + n > 0x0FFFFFFF);
    if (ext) {
        outb(io + ATA_DRIVE, 0x40 | (d->slave << 4)); delay400(d);
        outb(io + ATA_COUNT, 0); outb(io + ATA_LBA0, (lba >> 24) & 0xFF); outb(io + ATA_LBA1, 0); outb(io + ATA_LBA2, 0);
        outb(io + ATA_COUNT, n & 0xFF); outb(io + ATA_LBA0, lba & 0xFF); outb(io + ATA_LBA1, (lba >> 8) & 0xFF); outb(io + ATA_LBA2, (lba >> 16) & 0xFF);
        outb(io + ATA_CMD, write ? 0x35 : 0x25);
    } else {
        outb(io + ATA_DRIVE, 0xE0 | (d->slave << 4) | ((lba >> 24) & 0x0F)); delay400(d);
        outb(io + ATA_COUNT, n & 0xFF); outb(io + ATA_LBA0, lba & 0xFF); outb(io + ATA_LBA1, (lba >> 8) & 0xFF); outb(io + ATA_LBA2, (lba >> 16) & 0xFF);
        outb(io + ATA_CMD, write ? 0xCA : 0xC8);
    }
    outb(bm, write ? 0x01 : 0x09);                     /* start; bit 3 = transfer into memory */
    uint32_t t0 = timer_ticks();
    for (;;) {
        uint8_t bs = inb(bm + 2), st = inb(d->ctl);
        if (bs & 0x02) break;                          /* bus master error */
        if (!(bs & 0x01) && !(st & ST_BSY)) break;     /* finished */
        if (timer_ticks() - t0 > 5000) { outb(bm, 0); klog("ata: DMA timeout at lba %u", lba); return false; }
        boot_io_yield();
    }
    outb(bm, 0);
    uint8_t bs = inb(bm + 2), st = inb(io + 7);
    outb(bm + 2, bs | 0x06);
    if ((bs & 0x02) || (st & (ST_ERR | ST_DF))) { klog("ata: DMA error at lba %u (bm %02x, status %02x)", lba, bs, st); return false; }
    return true;
}

static bool ata_read(blkdev_t *d, uint64_t blk, uint32_t count, void *buf);
static bool ata_write(blkdev_t *d, uint64_t blk, uint32_t count, const void *buf);
static bool ata_flush(blkdev_t *d) {
    if (!d) return false;
    outb(d->io + ATA_CMD, d->lba48 ? 0xEA : 0xE7);     /* FLUSH CACHE (EXT) */
    delay400(d);
    if (wait_ready_ms(d->ctl, false, 5000) < -1) {
        blk_set_error(d, "ata: cache flush failed (status %02x err %02x)", inb(d->io + 7), inb(d->io + ATA_ERR));
        return false;
    }
    return true;
}
static const blkops_t ata_ops = { ata_read, ata_write, ata_flush };

/* ---------------- ATAPI: CD/DVD/Blu-ray drives on IDE (PIO packet commands) ---------------- */
static int atapi_wait(uint16_t io, uint16_t ctl, uint32_t ms) {
    uint32_t t0 = timer_ticks();
    for (;;) {
        uint8_t st = inb(ctl);
        if (!(st & ST_BSY)) return st;
        if (timer_ticks() - t0 > ms) return -1;
        task_yield();                       /* ATAPI polls also run after boot */
    }
}
/* one packet command: 0 done, 2 the drive reported an error (no disc, not ready), -1 no answer */
static int atapi_cmd(blkdev_t *d, const uint8_t *cdb, void *buf, uint32_t len) {
    uint16_t io = d->io, ctl = d->ctl;
    if (atapi_wait(io, ctl, 2000) < 0) return -1;
    outb(io + ATA_DRIVE, 0xA0 | (d->slave << 4));
    for (int i = 0; i < 15; i++) inb(ctl);
    uint32_t lim = len ? MIN(len, 0xF800u) : 0;
    outb(io + ATA_ERR, 0);                                   /* PIO */
    outb(io + ATA_LBA1, lim & 0xFF); outb(io + ATA_LBA2, lim >> 8);
    outb(io + ATA_CMD, 0xA0);                                /* PACKET */
    int st = atapi_wait(io, ctl, 2000);
    if (st < 0) return -1;
    if (st & ST_ERR) return 2;
    if (!(st & ST_DRQ)) return -1;
    uint16_t pkt[6] = { 0 }; memcpy(pkt, cdb, 12);
    outsw(io, pkt, 6);
    uint32_t got = 0;
    for (;;) {
        st = atapi_wait(io, ctl, 10000);                     /* a disc spinning up takes seconds */
        if (st < 0) return -1;
        if (st & ST_ERR) return 2;
        if (!(st & ST_DRQ)) break;
        uint32_t n = inb(io + ATA_LBA1) | (inb(io + ATA_LBA2) << 8);
        if (!n) break;
        for (uint32_t k = 0; k < n; k += 2) {                /* words the buffer has no room for are dropped */
            uint16_t w = inw(io);
            if (buf && got + 1 < len) { ((uint8_t *)buf)[got] = w & 0xFF; ((uint8_t *)buf)[got + 1] = w >> 8; }
            got += 2;
        }
    }
    return 0;
}
static bool atapi_read(blkdev_t *d, uint64_t blk, uint32_t n, void *buf) {
    uint8_t cdb[12] = { 0x28, 0, (uint8_t)(blk >> 24), (uint8_t)(blk >> 16), (uint8_t)(blk >> 8), (uint8_t)blk, 0, (uint8_t)(n >> 8), (uint8_t)n };
    for (int tries = 0; tries < 3; tries++) if (atapi_cmd(d, cdb, buf, n * 2048) == 0) return true;
    return false;
}
static bool atapi_write(blkdev_t *d, uint64_t blk, uint32_t n, const void *buf) { (void)d; (void)blk; (void)n; (void)buf; return false; }
static const blkops_t atapi_ops = { atapi_read, atapi_write, NULL };
static int atapi_media(blkdev_t *d) {
    int r = optical_media(d, atapi_cmd);
    static int last[8] = { -1, -1, -1, -1, -1, -1, -1, -1 };
    int k = (d->bus * 2 + d->slave) & 7;
    if (r != last[k]) { klog("atapi: %s: %s (%u sectors)", d->model, r ? "disc in" : "no disc", d->sectors); last[k] = r; }
    return r;
}
static bool atapi_eject(blkdev_t *d) { return optical_eject(d, atapi_cmd); }
static void atapi_identify(int bus, int slave) {
    uint16_t io = chans[bus].io, ctl = chans[bus].ctl;
    outb(io + ATA_DRIVE, 0xA0 | (slave << 4));
    for (int i = 0; i < 15; i++) inb(ctl);
    outb(io + ATA_CMD, 0xA1);                                /* IDENTIFY PACKET DEVICE */
    uint8_t st = 0;
    { uint32_t t0 = timer_ticks(); do { st = inb(io + 7); if (!(st & ST_BSY) && (st & (ST_DRQ | ST_ERR))) break; boot_io_yield(); } while (timer_ticks() - t0 < 1000); }
    if (st & ST_ERR || !(st & ST_DRQ)) return;
    uint16_t id[256];
    insw(io, id, 256);
    if (((id[0] >> 8) & 0x1F) != 5) return;                  /* not a CD/DVD drive (a tape, a ZIP drive) */
    blkdev_t *d = blk_register();
    if (!d) return;
    d->bus = bus; d->slave = slave; d->io = io; d->ctl = ctl;
    for (int i = 0; i < 20; i++) { d->model[i * 2] = id[27 + i] >> 8; d->model[i * 2 + 1] = id[27 + i] & 0xFF; }
    d->model[40] = 0;
    for (int i = 39; i >= 0 && d->model[i] == ' '; i--) d->model[i] = 0;
    d->ops = &atapi_ops; d->kind = "IDE"; d->driver = "cdrom";
    d->busno = bus; d->id = slave; d->bsize = 2048; d->max_blocks = 30;   /* 60 KB: under the byte-count limit */
    d->info.transport[0] = 0; snprintf(d->info.transport, sizeof d->info.transport, "ATA/ATAPI");
    d->info.physical_bsize = 2048; d->info.queues = 1; d->info.queue_depth = 1;
    d->removable = d->optical = true; d->media = atapi_media; d->eject = atapi_eject;
    atapi_media(d);                                          /* the disc in it now, if any */
    blk_commit(d);
}
static void identify(int bus, int slave) {
    uint16_t io = chans[bus].io, ctl = chans[bus].ctl;
    if (inb(io + 7) == 0xFF) return;                  /* floating bus */
    outb(ctl, 0x02);                                   /* nIEN: we poll */
    outb(io + ATA_DRIVE, 0xA0 | (slave << 4));
    for (int i = 0; i < 15; i++) inb(ctl);
    outb(io + ATA_COUNT, 0); outb(io + ATA_LBA0, 0); outb(io + ATA_LBA1, 0); outb(io + ATA_LBA2, 0);
    outb(io + ATA_CMD, 0xEC);
    uint8_t st = inb(io + 7);
    if (!st) return;
    { uint32_t t0 = timer_ticks(); while ((inb(io + 7) & ST_BSY) && timer_ticks() - t0 < 1000) boot_io_yield(); }
    if (inb(io + ATA_LBA1) == 0x14 && inb(io + ATA_LBA2) == 0xEB) { atapi_identify(bus, slave); return; }   /* a CD/DVD drive */
    if (inb(io + ATA_LBA1) || inb(io + ATA_LBA2)) return;   /* SATA signature: not an ATA disk */
    { uint32_t t0 = timer_ticks(); do { st = inb(io + 7); if (st & (ST_DRQ | ST_ERR)) break; boot_io_yield(); } while (timer_ticks() - t0 < 1000); }
    if (st & ST_ERR || !(st & ST_DRQ)) return;
    uint16_t id[256];
    insw(io, id, 256);
    blkdev_t *d = blk_register();
    if (!d) return;
    d->bus = bus; d->slave = slave; d->io = io; d->ctl = ctl;
    d->lba48 = (id[83] & (1 << 10)) != 0;
    d->dma = (id[49] & (1 << 8)) != 0;
    uint32_t s28 = id[60] | ((uint32_t)id[61] << 16);
    uint64_t s48 = id[100] | ((uint32_t)id[101] << 16) | ((uint64_t)id[102] << 32) | ((uint64_t)id[103] << 48);
    d->total_sectors = (d->lba48 && s48) ? s48 : s28;
    d->sectors = d->total_sectors > 0xFFFFFFFFull ? 0xFFFFFFFFu : (uint32_t)d->total_sectors;
    for (int i = 0; i < 20; i++) { d->model[i * 2] = id[27 + i] >> 8; d->model[i * 2 + 1] = id[27 + i] & 0xFF; }
    d->model[40] = 0;
    for (int i = 39; i >= 0 && d->model[i] == ' '; i--) d->model[i] = 0;
    if (!d->sectors) { kfree(d); return; }
    d->ops = &ata_ops; d->kind = "IDE"; d->driver = "atapi";
    d->busno = bus; d->id = slave; d->max_blocks = 128;
    /* IDENTIFY DEVICE metadata: serial words 10-19, firmware 23-26, and the
     * physical block size when word 106 says multiple logical sectors. */
    for (int i = 0; i < 10; i++) { d->info.serial[i * 2] = id[10 + i] >> 8; d->info.serial[i * 2 + 1] = id[10 + i] & 0xFF; }
    d->info.serial[20] = 0; for (int i = 19; i >= 0 && (d->info.serial[i] == ' ' || !d->info.serial[i]); i--) d->info.serial[i] = 0;
    for (int i = 0; i < 4; i++) { d->info.firmware[i * 2] = id[23 + i] >> 8; d->info.firmware[i * 2 + 1] = id[23 + i] & 0xFF; }
    d->info.firmware[8] = 0; for (int i = 7; i >= 0 && (d->info.firmware[i] == ' ' || !d->info.firmware[i]); i--) d->info.firmware[i] = 0;
    d->info.physical_bsize = 512;
    if ((id[106] & (1 << 14)) && (id[106] & 0xF)) d->info.physical_bsize = 512u << (id[106] & 0xF);
    snprintf(d->info.transport, sizeof d->info.transport, "ATA");
    d->info.queues = 1; d->info.queue_depth = 1;
    d->info.features |= BLK_F_FLUSH;
    if (d->lba48) d->info.features |= BLK_F_LBA64;
    if (id[85] & (1 << 5)) d->info.features |= BLK_F_WRITE_CACHE;
    d->info.health = BLK_HEALTH_UNKNOWN;
    blk_commit(d);
}
void ata_probe(void) {
    static bool setup;
    if (!setup) { dma_setup(); setup = true; }
    for (int b = 0; b < nchan; b++) for (int s = 0; s < 2; s++) identify(b, s);
}

static bool setup_cmd(blkdev_t *d, uint32_t lba, uint32_t n, bool write) {
    uint16_t io = d->io;
    if (wait_ready(io, d->ctl, false) < -1) { /* clear a stuck error by reselecting */ }
    if (d->lba48 && (lba + n > 0x0FFFFFFF || n > 256)) {
        outb(io + ATA_DRIVE, 0x40 | (d->slave << 4));
        delay400(d);
        outb(io + ATA_COUNT, (n >> 8) & 0xFF);
        outb(io + ATA_LBA0, (lba >> 24) & 0xFF); outb(io + ATA_LBA1, 0); outb(io + ATA_LBA2, 0);
        outb(io + ATA_COUNT, n & 0xFF);
        outb(io + ATA_LBA0, lba & 0xFF); outb(io + ATA_LBA1, (lba >> 8) & 0xFF); outb(io + ATA_LBA2, (lba >> 16) & 0xFF);
        outb(io + ATA_CMD, write ? 0x34 : 0x24);
    } else {
        outb(io + ATA_DRIVE, 0xE0 | (d->slave << 4) | ((lba >> 24) & 0x0F));
        delay400(d);
        outb(io + ATA_COUNT, n & 0xFF);
        outb(io + ATA_LBA0, lba & 0xFF); outb(io + ATA_LBA1, (lba >> 8) & 0xFF); outb(io + ATA_LBA2, (lba >> 16) & 0xFF);
        outb(io + ATA_CMD, write ? 0x30 : 0x20);
    }
    return true;
}
static bool ata_read(blkdev_t *d, uint64_t blk, uint32_t count, void *buf) {
    uint32_t lba = (uint32_t)blk;
    uint8_t *p = buf;
    if (chans[d->bus].bm && d->dma) {
        while (count) {
            uint32_t n = MIN(count, 128u);
            if (!dma_xfer(d, lba, n, false)) {
                d->dma = false; d->info.retries++;
                klog("ata: disk %d: falling back to PIO", d->index); break;
            }
            memcpy(p, bounce, n * 512);
            p += n * 512; lba += n; count -= n;
        }
        if (!count) return true;
    }
    while (count) {
        uint32_t n = MIN(count, 128u);
        setup_cmd(d, lba, n, false);
        for (uint32_t i = 0; i < n; i++) {
            delay400(d);
            if (wait_ready(d->io, d->ctl, true)) {
                klog("ata: read error at lba %u (status %02x err %02x)", lba + i, inb(d->io + 7), inb(d->io + ATA_ERR));
                blk_set_error(d, "ata: read error at lba %u (status %02x err %02x)", lba + i, inb(d->io + 7), inb(d->io + ATA_ERR));
                return false;
            }
            insw(d->io, p, 256); p += 512;
        }
        lba += n; count -= n;
    }
    return true;
}
static bool ata_write(blkdev_t *d, uint64_t blk, uint32_t count, const void *buf) {
    uint32_t lba = (uint32_t)blk;
    const uint8_t *p = buf;
    if (chans[d->bus].bm && d->dma) {
        while (count) {
            uint32_t n = MIN(count, 128u);
            memcpy(bounce, p, n * 512);
            if (!dma_xfer(d, lba, n, true)) {
                d->dma = false; d->info.retries++;
                klog("ata: disk %d: falling back to PIO", d->index); break;
            }
            p += n * 512; lba += n; count -= n;
        }
        if (!count) {
            return ata_flush(d);
        }
    }
    while (count) {
        uint32_t n = MIN(count, 128u);
        setup_cmd(d, lba, n, true);
        for (uint32_t i = 0; i < n; i++) {
            delay400(d);
            if (wait_ready(d->io, d->ctl, true)) {
                klog("ata: write error at lba %u (status %02x)", lba + i, inb(d->io + 7));
                blk_set_error(d, "ata: write error at lba %u (status %02x)", lba + i, inb(d->io + 7));
                return false;
            }
            outsw(d->io, p, 256); p += 512;
        }
        if (!ata_flush(d)) return false;
        lba += n; count -= n;
    }
    return true;
}
