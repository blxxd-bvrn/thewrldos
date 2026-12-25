/* LSI MegaRAID SAS MFI host adapter (SAS1078 / SAS2108, QEMU "megasas"
 * and "megasas-gen2"): polled, one command in flight at a time, feeding the
 * generic SCSI disk core (scsi.c). Register, frame and DCMD definitions follow
 * QEMU hw/scsi/mfi.h and hw/scsi/megasas.c. */
#include "kernel.h"
#include "disk.h"
#include "devmgr.h"

/* ---- MFI registers (mfi.h) ---- */
#define MFI_OMSG0 0x18
#define MFI_OMSK  0x34
#define MFI_ODCR0 0xa0
#define MFI_IQP   0x40
#define MFI_IQPL  0xc0
#define MFI_IQPH  0xc4
#define MFI_IDB   0x20
#define MFI_OSTS  0x30

/* Firmware state in OMSG0, and IDB transitions used if the BIOS left the
 * adapter in a different state. */
#define MFI_FWSTATE_MASK          0xF0000000u
#define MFI_FWSTATE_WAIT_HANDSHAKE 0x60000000u
#define MFI_FWSTATE_READY         0xB0000000u
#define MFI_FWSTATE_OPERATIONAL   0xC0000000u
#define MFI_FWSTATE_FAULT         0xF0000000u
#define MFI_FWINIT_READY          0x00000002u
#define MFI_FWINIT_CLEAR_HANDSHAKE 0x00000008u

/* ---- frames and commands ---- */
#define MFI_CMD_INIT        0x00
#define MFI_CMD_LD_SCSI_IO  0x03
#define MFI_CMD_DCMD        0x05
#define MFI_FRAME_SGL64     0x0002u
#define MFI_FRAME_SENSE64   0x0004u
#define MFI_FRAME_DIR_WRITE 0x0008u
#define MFI_FRAME_DIR_READ  0x0010u
#define MFI_QUEUE_FLAG_CONTEXT64 0x00000002u
#define MFI_DCMD_LD_GET_LIST 0x03010000u
#define MFI_STAT_OK                 0x00u
#define MFI_STAT_DEVICE_NOT_FOUND   0x0cu
#define MFI_STAT_INVALID_STATUS     0xffu
#define MFI_LD_LIST_SIZE 1032u      /* sizeof(mfi_ld_list): 8 + 64 * 16 */
#define MFI_MAX_LD 64u
#define MFI_CMD_TIMEOUT_MS 10000u

typedef struct PACKED {
    uint8_t frame_cmd;
    uint8_t sense_len;
    uint8_t cmd_status;
    uint8_t scsi_status;
    uint8_t target_id;
    uint8_t lun_id;
    uint8_t cdb_len;
    uint8_t sge_count;
    uint64_t context;
    uint16_t flags;
    uint16_t timeout;
    uint32_t data_len;
} mfi_header_t;

typedef struct PACKED {
    uint64_t addr;
    uint32_t len;
} mfi_sg64_t;

typedef struct PACKED {
    uint32_t flags;
    uint32_t rq_entries;
    uint32_t rq_addr_lo, rq_addr_hi;
    uint32_t pi_addr_lo, pi_addr_hi;
    uint32_t ci_addr_lo, ci_addr_hi;
} mfi_init_qinfo_t;

typedef struct PACKED {
    mfi_header_t hdr;
    uint32_t qinfo_new_addr_lo, qinfo_new_addr_hi;
    uint32_t qinfo_old_addr_lo, qinfo_old_addr_hi;
    uint32_t reserved[6];
} mfi_init_t;

typedef struct PACKED {
    mfi_header_t hdr;
    uint32_t sense_addr_lo, sense_addr_hi;
    uint8_t cdb[16];
    mfi_sg64_t sgl[1];                 /* offset 48 */
} mfi_pass_t;

typedef struct PACKED {
    mfi_header_t hdr;
    uint32_t opcode;                   /* offset 24 */
    uint8_t mbox[12];                  /* offset 28..39 */
    mfi_sg64_t sgl[1];                 /* offset 40 */
} mfi_dcmd_t;

_Static_assert(sizeof(mfi_header_t) == 24, "mfi_frame_header layout");
_Static_assert(sizeof(mfi_sg64_t) == 12, "mfi_sg64 layout");
_Static_assert(sizeof(mfi_init_qinfo_t) == 32, "mfi_init_qinfo layout");
_Static_assert(sizeof(mfi_init_t) == 64, "mfi_init_frame layout");
_Static_assert(offsetof(mfi_pass_t, cdb) == 32, "mfi_pass_frame cdb offset");
_Static_assert(offsetof(mfi_pass_t, sgl) == 48, "mfi_pass_frame sgl offset");
_Static_assert(offsetof(mfi_dcmd_t, sgl) == 40, "mfi_dcmd_frame sgl offset");

typedef struct {
    volatile uint8_t *regs;            /* mapped MMIO registers */
    uint8_t *frame;                    /* 2048 bytes, 64-byte aligned, low DMA */
    mfi_init_qinfo_t *qinfo;           /* 64-byte aligned, low DMA */
    uint64_t *rq;                      /* reply queue: up to 64 x 8-byte contexts */
    uint8_t *idx;                      /* low DMA block holding producer/consumer */
    volatile uint32_t *pi;             /* producer index, written by firmware */
    volatile uint32_t *ci;             /* consumer index, written by us */
    uint8_t *sense;                    /* 64-byte aligned sense buffer */
    uint8_t *buf;                      /* 64 KiB bounce buffer for SCSI I/O */
    uint8_t *dcmd;                     /* DCMD data buffer */
    uint32_t rq_entries;
    uint32_t fw_cmds, fw_sge;
    uint32_t consumer;                 /* local consumer slot */
    uint32_t prod_seen;                /* last acknowledged producer index */
    uint64_t ctx;
    uint32_t err_logs;
    bool dead;                         /* command timed out; never reuse frame */
    scsi_host_t host;
} megasas_t;

static inline uint32_t mfi_le32(const uint8_t *p) {
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}
static inline uint64_t mfi_le64(const uint8_t *p) {
    return (uint64_t)mfi_le32(p) | (uint64_t)mfi_le32(p + 4) << 32;
}

static inline uint32_t ms_rd(megasas_t *m, int off) {
    return *(volatile uint32_t *)(m->regs + off);
}
static inline void ms_wr(megasas_t *m, int off, uint32_t v) {
    *(volatile uint32_t *)(m->regs + off) = v;
}

/* Release DMA buffers and state after a failed probe. Never called once a disk
 * is claimed, and not after an init-command timeout where the adapter may
 * still hold DMA addresses to these buffers. */
static void ms_free(megasas_t *m) {
    if (!m) return;
    kfree_aligned(m->frame);
    kfree_aligned(m->qinfo);
    kfree_aligned(m->rq);
    kfree_aligned(m->idx);
    kfree_aligned(m->sense);
    kfree_aligned(m->buf);
    kfree_aligned(m->dcmd);
    kfree(m);
}

/* Ring the inbound queue doorbell and wait for this command's reply entry.
 * The frame itself is also polled: with interrupts masked (OMSK = all ones)
 * QEMU writes the frame and the reply slot but leaves the producer index at 0,
 * so the reply slot must match the context in either case. */
static bool ms_issue(megasas_t *m, uint64_t ctx, uint32_t timeout_ms) {
    uint64_t fa = dma_addr(m->frame);
    __sync_synchronize();
    ms_wr(m, MFI_IQPH, (uint32_t)(fa >> 32));
    ms_wr(m, MFI_IQPL, (uint32_t)fa);
    __sync_synchronize();
    uint32_t t0 = timer_ticks();
    volatile uint8_t *status = m->frame + offsetof(mfi_header_t, cmd_status);
    for (;;) {
        uint32_t prod = *m->pi;
        if (prod != m->prod_seen) {
            bool matched = false;
            uint32_t guard = 0;
            while (m->prod_seen != prod && guard < m->rq_entries) {
                uint64_t entry = m->rq[m->consumer % m->rq_entries];
                m->consumer = (m->consumer + 1) % m->rq_entries;
                m->prod_seen = (m->prod_seen + 1) % m->rq_entries;
                guard++;
                if (entry == ctx) matched = true;
            }
            *m->ci = m->consumer;
            __sync_synchronize();
            if (matched) return true;
        }
        __sync_synchronize();
        if (*status != MFI_STAT_INVALID_STATUS) {
            /* Polled (no-interrupt) completion: accept only once the reply
             * slot for our consumer position carries this command's context. */
            uint64_t entry = m->rq[m->consumer % m->rq_entries];
            if (entry == ctx) {
                *m->ci = m->consumer;
                __sync_synchronize();
                return true;
            }
        }
        if (timer_ticks() - t0 > timeout_ms) {
            klog("megasas: command %02x timed out after %u ms (ctx %llu, frame status 0x%02x, producer %u, consumer %u)",
                 m->frame[0], timeout_ms, (unsigned long long)ctx, *status, *m->pi, m->consumer);
            m->dead = true;
            return false;
        }
        boot_io_yield();
    }
}

static int ms_dcmd(megasas_t *m, uint32_t opcode, void *data, uint32_t len) {
    if (m->dead || !data || !len || len > 65536) return -1;
    memset(m->frame, 0, 2048);
    mfi_dcmd_t *f = (mfi_dcmd_t *)m->frame;
    uint64_t ctx = ++m->ctx;
    f->hdr.frame_cmd = MFI_CMD_DCMD;
    f->hdr.cmd_status = MFI_STAT_INVALID_STATUS;
    f->hdr.target_id = 0;
    f->hdr.lun_id = 0;
    f->hdr.cdb_len = 0;
    f->hdr.sge_count = 1;
    f->hdr.context = ctx;
    f->hdr.flags = MFI_FRAME_SGL64 | MFI_FRAME_DIR_READ;
    f->hdr.timeout = 30;
    f->hdr.data_len = len;
    f->opcode = opcode;
    uint64_t pa = dma_addr(data);
    f->sgl[0].addr = pa;
    f->sgl[0].len = len;
    __sync_synchronize();
    if (!ms_issue(m, ctx, MFI_CMD_TIMEOUT_MS)) return -1;
    mfi_dcmd_t *rf = (mfi_dcmd_t *)m->frame;
    if (rf->hdr.cmd_status != MFI_STAT_OK) {
        klog("megasas: DCMD %08x failed (command status 0x%02x)", opcode, rf->hdr.cmd_status);
        return -1;
    }
    return 0;
}

static int ms_exec(scsi_host_t *h, int target, int lun, const uint8_t *cdb, int cdblen, void *buf, uint32_t len, int dir) {
    megasas_t *m = h->priv;
    h->sense_len = 0;
    if (!m || m->dead) return -1;
    if (lun != 0 || target < 0 || target >= (int)MFI_MAX_LD) return -1;
    if (cdblen <= 0 || cdblen > 16 || !cdb) return -1;
    if (dir < 0 || dir > 2) return -1;
    if (len > 65536 || (dir == 0 && len != 0) || (len && !buf)) return -1;

    memset(m->frame, 0, 2048);
    memset(m->sense, 0, 64);
    mfi_pass_t *f = (mfi_pass_t *)m->frame;
    uint64_t ctx = ++m->ctx;
    f->hdr.frame_cmd = MFI_CMD_LD_SCSI_IO;
    f->hdr.cmd_status = MFI_STAT_INVALID_STATUS;
    f->hdr.scsi_status = 0;
    f->hdr.sense_len = 64;
    f->hdr.target_id = (uint8_t)target;
    f->hdr.lun_id = 0;
    f->hdr.cdb_len = (uint8_t)cdblen;
    f->hdr.sge_count = 1;
    f->hdr.context = ctx;
    f->hdr.flags = MFI_FRAME_SGL64 | MFI_FRAME_SENSE64;
    if (dir == 1) f->hdr.flags |= MFI_FRAME_DIR_READ;
    else if (dir == 2) f->hdr.flags |= MFI_FRAME_DIR_WRITE;
    f->hdr.timeout = 30;
    f->hdr.data_len = dir ? len : 0;
    uint64_t spa = dma_addr(m->sense);
    f->sense_addr_lo = (uint32_t)spa;
    f->sense_addr_hi = (uint32_t)(spa >> 32);
    memcpy(m->frame + 32, cdb, (size_t)cdblen);       /* pass_frame.cdb */
    uint64_t bpa = dma_addr(m->buf);
    f->sgl[0].addr = bpa;
    /* QEMU rejects a zero-length SGE, even for a no-data command. */
    f->sgl[0].len = len ? len : 1;
    if (dir == 2 && len) memcpy(m->buf, buf, len);
    __sync_synchronize();
    if (!ms_issue(m, ctx, MFI_CMD_TIMEOUT_MS)) return -1;

    mfi_pass_t *rf = (mfi_pass_t *)m->frame;
    uint8_t cstat = rf->hdr.cmd_status;
    uint8_t sstat = rf->hdr.scsi_status;
    if (sstat != 0) {
        uint32_t n = rf->hdr.sense_len;
        if (n > (uint32_t)sizeof h->sense) n = (uint32_t)sizeof h->sense;
        if (n) {
            memcpy(h->sense, m->sense, n);
            h->sense_len = (int)n;
        }
        return (int)sstat;
    }
    if (cstat == MFI_STAT_OK) {
        if (dir == 1 && len) memcpy(buf, m->buf, len);
        return 0;
    }
    /* Empty scan targets report DEVICE_NOT_FOUND; do not spam the log for them. */
    if (cstat != MFI_STAT_DEVICE_NOT_FOUND && m->err_logs < 8) {
        m->err_logs++;
        klog("megasas: command %02x target %d lun %d failed (command status 0x%02x, SCSI status 0x%02x)",
             cdb[0], target, lun, cstat, sstat);
    }
    return -1;
}

static int nhost;
static bool megasas_match(const pci_dev_t *p) {
    /* 0x0060: SAS1078 / MegaRAID SAS 8708EM2; 0x0079: SAS2108 / MegaRAID SAS 9260.
     * Newer SAS2208/2308 parts are deliberately left out: their register and
     * queue interfaces are not verified here. */
    return p->vendor == 0x1000 && (p->device == 0x0060 || p->device == 0x0079);
}
DRIVER_PCI(drv_megasas, "megaraid_sas", "LSI MegaRAID SAS RAID controllers", DC_STORAGE, megasas_match);

static void megasas_init(pci_dev_t *pd) {
    megasas_t *m = kzalloc(sizeof *m);
    if (!m) { klog("megasas: %02x:%02x.%d: out of memory", pd->bus, pd->dev, pd->fn); return; }

    /* gen1: MMIO in BAR0; gen2: MMIO in BAR1. Try the expected one first, then
     * the other, ignoring I/O BARs. */
    int pref = (pd->device == 0x0079) ? 1 : 0;
    uint64_t phys = 0;
    int bar = -1;
    for (int k = 0; k < 2 && !phys; k++) {
        int i = k ? (pref ^ 1) : pref;
        bool is_io = false;
        uint64_t pa = pci_bar64(pd, i, &is_io);
        if (pa && !is_io) { phys = pa; bar = i; }
    }
    if (!phys) {
        klog("megasas: %02x:%02x.%d: no usable MMIO BAR", pd->bus, pd->dev, pd->fn);
        kfree(m);
        return;
    }
    uintptr_t va = paging_map_mmio(phys, 0x4000);
    if (!va) {
        klog("megasas: %02x:%02x.%d: cannot map MMIO BAR%d at %llx",
             pd->bus, pd->dev, pd->fn, bar, (unsigned long long)phys);
        kfree(m);
        return;
    }
    pci_enable(pd, false, true);
    m->regs = (volatile uint8_t *)va;

    /* Mask interrupts (QEMU soft-resets to READY when they are disabled), wait
     * for READY, nudging WAIT_HANDSHAKE/OPERATIONAL firmware as Linux does. */
    ms_wr(m, MFI_OMSK, 0xFFFFFFFFu);
    uint32_t t0 = timer_ticks(), val = 0, last_st = ~0u;
    for (;;) {
        val = ms_rd(m, MFI_OMSG0);
        uint32_t st = val & MFI_FWSTATE_MASK;
        if (st == MFI_FWSTATE_READY) break;
        if (st == MFI_FWSTATE_FAULT) {
            klog("megasas: %02x:%02x.%d: firmware fault (OMSG0=%08x)", pd->bus, pd->dev, pd->fn, val);
            ms_free(m);
            return;
        }
        if (st != last_st) {
            if (st == MFI_FWSTATE_WAIT_HANDSHAKE) ms_wr(m, MFI_IDB, MFI_FWINIT_CLEAR_HANDSHAKE);
            else if (st == MFI_FWSTATE_OPERATIONAL) ms_wr(m, MFI_IDB, MFI_FWINIT_READY);
            last_st = st;
        }
        if (timer_ticks() - t0 > 5000) {
            klog("megasas: %02x:%02x.%d: firmware not ready after 5 s (OMSG0=%08x)",
                 pd->bus, pd->dev, pd->fn, val);
            ms_free(m);
            return;
        }
        boot_io_yield();
    }

    uint32_t fw_cmds = val & 0xFFFFu;
    uint32_t fw_sge = (val >> 16) & 0xFFu;
    if (fw_cmds < 8) {
        klog("megasas: %02x:%02x.%d: firmware reports %u commands; using 8",
             pd->bus, pd->dev, pd->fn, fw_cmds);
        fw_cmds = 8;
    }
    m->fw_cmds = fw_cmds;
    m->fw_sge = fw_sge;
    uint32_t rq_entries = MIN(fw_cmds, 64u);
    m->rq_entries = rq_entries;
    m->consumer = 0;
    m->prod_seen = 0;

    /* QEMU maps 2048 bytes (MAX_SGE * sizeof(union mfi_sgl)) from the frame
     * address, so each frame gets its own 2048-byte low, aligned allocation. */
    m->frame = kmalloc_aligned_low(2048, 64);
    m->qinfo = kmalloc_aligned_low(64, 64);
    m->rq = kmalloc_aligned_low(64 * sizeof(uint64_t), 64);
    m->idx = kmalloc_aligned_low(64, 64);
    m->sense = kmalloc_aligned_low(64, 64);
    m->buf = kmalloc_aligned_low(65536, 4096);
    m->dcmd = kmalloc_aligned_low(2048, 64);
    if (!m->frame || !m->qinfo || !m->rq || !m->idx || !m->sense || !m->buf || !m->dcmd) {
        klog("megasas: %02x:%02x.%d: out of DMA memory", pd->bus, pd->dev, pd->fn);
        ms_free(m);
        return;
    }
    memset(m->frame, 0, 2048);
    memset(m->qinfo, 0, 64);
    memset(m->rq, 0, 64 * sizeof(uint64_t));
    memset(m->idx, 0, 64);
    memset(m->sense, 0, 64);
    memset(m->dcmd, 0, 2048);
    m->pi = (volatile uint32_t *)(void *)m->idx;
    m->ci = (volatile uint32_t *)(void *)(m->idx + 4);

    uint64_t qi_pa = dma_addr(m->qinfo);
    uint64_t rq_pa = dma_addr(m->rq);
    uint64_t pi_pa = dma_addr(m->idx);
    uint64_t ci_pa = dma_addr(m->idx + 4);
    mfi_init_qinfo_t *qi = m->qinfo;
    qi->flags = MFI_QUEUE_FLAG_CONTEXT64;
    qi->rq_entries = rq_entries;
    qi->rq_addr_lo = (uint32_t)rq_pa; qi->rq_addr_hi = (uint32_t)(rq_pa >> 32);
    qi->pi_addr_lo = (uint32_t)pi_pa; qi->pi_addr_hi = (uint32_t)(pi_pa >> 32);
    qi->ci_addr_lo = (uint32_t)ci_pa; qi->ci_addr_hi = (uint32_t)(ci_pa >> 32);

    mfi_init_t *in = (mfi_init_t *)m->frame;
    uint64_t ictx = ++m->ctx;
    in->hdr.frame_cmd = MFI_CMD_INIT;
    in->hdr.cmd_status = MFI_STAT_INVALID_STATUS;
    in->hdr.sge_count = 0;
    in->hdr.data_len = 0;
    in->hdr.timeout = 0;
    in->hdr.context = ictx;
    in->qinfo_new_addr_lo = (uint32_t)qi_pa;
    in->qinfo_new_addr_hi = (uint32_t)(qi_pa >> 32);
    __sync_synchronize();
    if (!ms_issue(m, ictx, MFI_CMD_TIMEOUT_MS)) {
        klog("megasas: %02x:%02x.%d: MFI init command timed out", pd->bus, pd->dev, pd->fn);
        /* Keep the DMA buffers: the adapter may still reference the frame. */
        return;
    }
    mfi_init_t *ir = (mfi_init_t *)m->frame;
    if (ir->hdr.cmd_status != MFI_STAT_OK) {
        klog("megasas: %02x:%02x.%d: MFI init failed (command status 0x%02x)",
             pd->bus, pd->dev, pd->fn, ir->hdr.cmd_status);
        ms_free(m);
        return;
    }

    m->host.exec = ms_exec;
    m->host.priv = m;
    m->host.driver = "megaraid_sas";
    m->host.busno = nhost++;
    m->host.max_target = 15;
    m->host.max_lun = 0;               /* LD SCSI IO only has LUN 0 */
    m->host.max_xfer = 65536;
    m->host.queue_depth = MIN(m->fw_cmds, 64u);
    snprintf(m->host.transport, sizeof m->host.transport, "megaraid_sas");

    /* Discover logical drives (target IDs and sizes). */
    int max_target = 15;
    uint32_t ld_count = 0;
    memset(m->dcmd, 0, 2048);
    if (ms_dcmd(m, MFI_DCMD_LD_GET_LIST, m->dcmd, MFI_LD_LIST_SIZE) == 0) {
        const uint8_t *b = m->dcmd;
        uint32_t n = mfi_le32(b);
        if (n > MFI_MAX_LD) n = MFI_MAX_LD;
        int max_id = 0;
        for (uint32_t i = 0; i < n; i++) {
            const uint8_t *e = b + 8 + i * 16;
            unsigned tid = e[0];
            unsigned state = e[4];
            uint64_t blocks = mfi_le64(e + 8);
            const char *sname = state == 0 ? "offline" : state == 1 ? "partially degraded" :
                                state == 2 ? "degraded" : state == 3 ? "optimal" : "unknown";
            klog("megasas: logical drive %u: target %u, state %s (%u), %llu blocks",
                 i, tid, sname, state, (unsigned long long)blocks);
            if ((int)tid > max_id) max_id = (int)tid;
        }
        ld_count = n;
        klog("megasas: firmware reports %u logical drive(s)", ld_count);
        max_target = n > 0 ? MIN(max_id, 63) : 15;
    } else {
        klog("megasas: LD_GET_LIST failed; falling back to scanning targets 0-15");
    }
    m->host.max_target = max_target;
    klog("megasas: LSI MegaRAID SAS %04x at %llx (MMIO BAR%d): %u cmd slots, %u reply entries, %u SGEs, %u logical drive(s), targets 0-%d",
         (unsigned)pd->device, (unsigned long long)phys, bar, m->fw_cmds, m->rq_entries,
         m->fw_sge, ld_count, max_target);

    dev_claim(pd, &drv_megasas, "LSI MegaRAID SAS (MFI)");
    scsi_scan(&m->host);
}

void megasas_probe(void) {
    pci_dev_t *devs;
    int n = pci_list(&devs);
    for (int i = 0; i < n; i++)
        if (megasas_match(&devs[i])) megasas_init(&devs[i]);
}
