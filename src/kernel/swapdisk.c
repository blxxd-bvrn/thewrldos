/* Optional raw disk swap partition backend.
 *
 * Lazily scans the block devices for a Linux swap partition (MBR type 0x82 or a
 * GPT entry whose type is Linux swap / contains "swap") and validates the swap
 * header signature at offset 4086 of the first 4096-byte page ("SWAPSPACE2").
 * Nothing is written during probing and unknown partitions are never touched.
 * I/O uses 512-byte sectors (8 per 4096-byte page); the first 8 sectors are the
 * swap header page, so page 0 starts right after it. */
#include "kernel.h"
#include "disk.h"
#include "part.h"
#include "swapdisk.h"

/* Provided by blk.c (used by the removable-media layer). */
bool blk_dead(blkdev_t *d);

static bool probed;
static bool found;
static blkdev_t *swap_dev;
static uint32_t swap_start_lba;      /* first data sector (partition lba + 8) */
static uint64_t swap_pages;
static char swap_name[96];

/* Swap I/O can run from a page fault (interrupts off). The block drivers poll and
 * use timer_ticks() for timeouts, so service interrupts while the I/O runs, with
 * task preemption held off so the half-updated fault state cannot be scheduled
 * into another task. */
static bool swap_blk_read(blkdev_t *d, uint32_t lba, uint32_t count, void *buf) {
    uintptr_t f = irq_save();
    task_preempt_disable();
    sti();
    bool ok = blk_read(d, lba, count, buf);
    cli();
    task_preempt_enable();
    irq_restore(f);
    return ok;
}
static bool swap_blk_write(blkdev_t *d, uint32_t lba, uint32_t count, const void *buf) {
    uintptr_t f = irq_save();
    task_preempt_disable();
    sti();
    bool ok = blk_write(d, lba, count, buf);
    cli();
    task_preempt_enable();
    irq_restore(f);
    return ok;
}

/* Linux swap partition type GUID (0657FD6D-A4AB-43C4-84E5-0933C84B4F4F). */
static const uint8_t gpt_linux_swap[16] = {
    0x6D, 0xFD, 0x57, 0x06, 0xAB, 0xA4, 0xC4, 0x43,
    0x84, 0xE5, 0x09, 0x33, 0xC8, 0x4B, 0x4F, 0x4F
};

static bool contains_ci(const char *hay, const char *needle) {
    size_t n = strlen(needle);
    if (!n) return true;
    for (; *hay; hay++) if (!strncasecmp(hay, needle, n)) return true;
    return false;
}

static bool try_candidate(blkdev_t *d, uint64_t lba, uint64_t sectors, int partno, int diskno) {
    if (!d || !d->ops || sectors < 16) return false;
    if (lba >= d->sectors) return false;
    if (sectors > (uint64_t)d->sectors - lba) return false;

    uint8_t *hdr = (uint8_t *)kmalloc(4096);
    if (!hdr) return false;
    bool ok = swap_blk_read(d, (uint32_t)lba, 8, hdr);
    if (ok && memcmp(hdr + 4086, "SWAPSPACE2", 10) != 0) ok = false;
    kfree(hdr);
    if (!ok) return false;

    uint64_t pages = sectors / 8 - 1;      /* 8 sectors per page, minus the header page */
    if (pages > (1ull << 32)) pages = 1ull << 32;
    if (!pages) return false;

    swap_dev = d;
    swap_start_lba = (uint32_t)(lba + 8);
    swap_pages = pages;
    snprintf(swap_name, sizeof swap_name, "disk %d partition %d (Linux swap)", diskno, partno);
    found = true;
    return true;
}

static void probe(void) {
    if (probed) return;
    probed = true;

    int n = blk_count();
    for (int i = 0; i < n && !found; i++) {
        blkdev_t *d = blk_get(i);
        if (!d || d->dead || d->optical || d->removable || d->sectors == 0) continue;
        if (!d->ops) continue;
        int diskno = d->index >= 0 ? d->index : i;

        part_disk_info_t info;
        part_probe_disk(d, &info);
        if (info.style == PART_STYLE_GPT) {
            for (int j = 0; j < info.gpt_nparts && !found; j++) {
                const part_gpt_part_t *gp = &info.gpt_parts[j];
                bool is_swap = contains_ci(gp->type_name, "swap") ||
                               memcmp(gp->type_guid, gpt_linux_swap, 16) == 0;
                if (!is_swap) continue;
                if (gp->last_lba < gp->first_lba) continue;
                uint64_t sectors = gp->last_lba - gp->first_lba + 1;
                try_candidate(d, gp->first_lba, sectors, j + 1, diskno);
            }
        } else {
            part_t parts[4];
            if (mbr_read(d, parts)) {
                for (int j = 0; j < 4 && !found; j++) {
                    if (parts[j].type == 0x82 && parts[j].sectors > 0)
                        try_candidate(d, parts[j].lba, parts[j].sectors, j + 1, diskno);
                }
            }
        }
    }

    if (found) {
        klog("swap: using %s, %llu pages (%llu MB)", swap_name,
             (unsigned long long)swap_pages,
             (unsigned long long)((swap_pages * 4096ull) / (1024ull * 1024ull)));
    }
}

int swapdisk_present(void) {
    if (!probed) probe();
    return found && swap_dev && !blk_dead(swap_dev) ? 1 : 0;
}

uint64_t swapdisk_total_pages(void) {
    return swapdisk_present() ? swap_pages : 0;
}

int swapdisk_read_page(uint64_t idx, void *buf) {
    if (!swapdisk_present() || !buf || idx >= swap_pages) return 0;
    if (blk_dead(swap_dev)) return 0;
    uint64_t lba = (uint64_t)swap_start_lba + idx * 8;
    if (lba + 8 > 0xFFFFFFFFull) return 0;
    return swap_blk_read(swap_dev, (uint32_t)lba, 8, buf) ? 1 : 0;
}

int swapdisk_write_page(uint64_t idx, const void *buf) {
    if (!swapdisk_present() || !buf || idx >= swap_pages) return 0;
    if (blk_dead(swap_dev)) return 0;
    uint64_t lba = (uint64_t)swap_start_lba + idx * 8;
    if (lba + 8 > 0xFFFFFFFFull) return 0;
    /* blk_write flushes the device's write cache. */
    return swap_blk_write(swap_dev, (uint32_t)lba, 8, buf) ? 1 : 0;
}

const char *swapdisk_name(void) {
    return swapdisk_present() ? swap_name : "";
}
