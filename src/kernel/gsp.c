/* GSP firmware layout, shared queues, RPC framing and boot-stage orchestration.
 *
 * Everything hardware-specific goes through gsp_ops_t; the same code is
 * compiled for the kernel and for the host test suite (tools/gsptest.c). The
 * NVIDIA GSP firmware images remain external signed blobs loaded through
 * gsp_fw_load(). See src/include/gsp.h and docs/GSP.md. */
#include "kernel.h"
#include "gsp.h"

/* ---------------- small helpers ---------------- */

static inline void barrier(void) { __sync_synchronize(); }

static uint32_t rd32(const void *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static uint64_t rd64(const void *p) { uint64_t v; memcpy(&v, p, 8); return v; }
static void wr32(void *p, uint32_t v) { memcpy(p, &v, 4); }
static void wr64(void *p, uint64_t v) { memcpy(p, &v, 8); }

static void gsp_log(gsp_state_t *g, const char *fmt, ...) {
    if (g && g->ops.log) {
        char b[224];
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(b, sizeof b, fmt, ap);
        va_end(ap);
        g->ops.log(g->ops.ctx, "%s", b);
    }
}

static gsp_err_t gsp_fail(gsp_state_t *g, gsp_err_t err, const char *msg) {
    if (g) {
        snprintf(g->last_error, sizeof g->last_error, "%s", msg ? msg : gsp_err_name(err));
        if (g->ops.log) g->ops.log(g->ops.ctx, "gsp: %s: %s", g->stage[0] ? g->stage : "gsp", g->last_error);
    }
    return err;
}

gsp_err_t gsp_fb_size_read(gsp_state_t *g, uint64_t *out) {
    if (!g || !out) return GSP_ERR_ARG;
    if (!g->ops.mmio_read) return GSP_ERR_NO_DEVICE;
    uint32_t r;
    if (g->chip.family == GSP_FAMILY_GA10X) {
        r = g->ops.mmio_read(g->ops.ctx, GSP_FB_REG_GA10X_SIZE);
        uint64_t size = (uint64_t)r << 20;
        if (!size) return GSP_ERR_HW;
        *out = size;
        return GSP_OK;
    }
    /* Turing/Volta/Ampere GA100 style: NV_PFB_PRI_MMU_LOCAL_MEMORY_SIZE layout. */
    r = g->ops.mmio_read(g->ops.ctx, GSP_FB_REG_GP10X_SIZE);
    uint32_t lmag = (r & 0x000003f0u) >> 4;
    uint32_t lsca = r & 0x0000000fu;
    if (!lmag || lsca > 40) return GSP_ERR_HW;
    uint64_t size = (uint64_t)lmag << (lsca + 20);
    if (r & 0x40000000u) size = size / 16 * 15;
    if (!size) return GSP_ERR_HW;
    *out = size;
    return GSP_OK;
}

gsp_err_t gsp_vga_workspace_addr(gsp_state_t *g, uint64_t fb_size, uint64_t *out) {
    if (!g || !out || fb_size < 0x200000) return GSP_ERR_ARG;
    uint64_t base = fb_size - 0x100000;
    uint32_t reg = g->ops.mmio_read ? g->ops.mmio_read(g->ops.ctx, GSP_VGA_WORKSPACE_REG) : 0;
    uint64_t addr;
    if (!(reg & 0x00000008u)) addr = base;
    else {
        addr = (uint64_t)(reg & 0xffffff00u) << 8;
        if (addr < base) addr = fb_size - 0x20000;
    }
    if (addr < 0x20000 || addr >= fb_size) return GSP_ERR_HW;
    *out = addr;
    return GSP_OK;
}

uint64_t gsp_libos_id8(const char *name) {
    uint64_t id = 0;
    if (!name) return 0;
    for (int i = 0; i < 8 && name[i]; i++) id = (id << 8) | (uint8_t)name[i];
    return id;
}

/* ---------------- registry RPC payload ---------------- */

static const struct { const char *key; uint32_t value; } required_registry[] = {
    { "RMSecBusResetEnable", 1 },
    { "RMForcePcieConfigSave", 1 },
    { "RMDevidCheckIgnore", 1 },
};

uint32_t gsp_registry_build(uint8_t *buf, size_t cap, int version_id) {
    (void)version_id;
    if (!buf) return 0;
    uint32_t n = (uint32_t)(sizeof required_registry / sizeof required_registry[0]);
    size_t need = sizeof(gsp_registry_table_t) + (size_t)n * sizeof(gsp_registry_entry_t);
    for (uint32_t i = 0; i < n; i++) need += strlen(required_registry[i].key) + 1;
    if (cap < need) return 0;
    memset(buf, 0, need);
    wr32(buf + 0, (uint32_t)need);
    wr32(buf + 4, n);
    size_t off = sizeof(gsp_registry_table_t) + (size_t)n * sizeof(gsp_registry_entry_t);
    for (uint32_t i = 0; i < n; i++) {
        uint8_t *e = buf + sizeof(gsp_registry_table_t) + (size_t)i * sizeof(gsp_registry_entry_t);
        size_t kl = strlen(required_registry[i].key) + 1;
        wr32(e + 0, (uint32_t)off);     /* nameOffset */
        e[4] = 1;                       /* DWORD */
        wr32(e + 8, required_registry[i].value);
        wr32(e + 12, 4);
        memcpy(buf + off, required_registry[i].key, kl);
        off += kl;
    }
    return (uint32_t)need;
}

/* ---------------- RPC framing and ring queues ---------------- */

uint32_t gsp_rpc_build(uint8_t *buf, size_t cap, uint32_t fn, const void *payload,
                       uint32_t payload_size, uint32_t seq) {
    if (!buf) return 0;
    uint64_t total = (uint64_t)GSP_RPC_HDR_SIZE + payload_size;
    if (total > cap || total > GSP_MAX_RPC_SIZE) return 0;
    if (payload_size && !payload) return 0;
    memset(buf, 0, GSP_RPC_HDR_SIZE);
    wr32(buf + 0, GSP_RPC_HEADER_VERSION);
    wr32(buf + 4, GSP_RPC_SIGNATURE);
    wr32(buf + 8, (uint32_t)total);
    wr32(buf + 12, fn);
    wr32(buf + 16, 0xffffffffu);
    wr32(buf + 20, 0xffffffffu);
    wr32(buf + 24, seq);
    wr32(buf + 28, 0);
    if (payload_size) memcpy(buf + GSP_RPC_HDR_SIZE, payload, payload_size);
    return (uint32_t)total;
}

static gsp_queue_hdr_t *queue_hdr(gsp_state_t *g, bool status_queue) {
    if (!g || !g->shm) return NULL;
    return (gsp_queue_hdr_t *)(g->shm + (status_queue ? g->layout.msgq_offset : g->layout.cmdq_offset));
}

/* A queue's own header holds its tx header; the peer's read pointer (index
 * consumed by the other side) lives in the other queue header at byte 32,
 * matching the NVIDIA shared-memory layout. */
static gsp_err_t queue_push(gsp_state_t *g, bool status_queue, const uint8_t *rpc, uint32_t rpc_len) {
    if (!g || !g->prepared || !rpc || rpc_len < GSP_RPC_HDR_SIZE || rpc_len > GSP_MAX_RPC_SIZE)
        return GSP_ERR_ARG;
    gsp_queue_hdr_t *own = queue_hdr(g, status_queue);
    gsp_queue_hdr_t *other = queue_hdr(g, !status_queue);
    if (!own || !other || own->msg_size != GSP_QUEUE_MSG_SIZE || own->entry_off != GSP_PAGE_SIZE ||
        own->msg_count == 0 || own->msg_count > 64)
        return gsp_fail(g, GSP_ERR_HW, "bad shared queue header");
    uint32_t cnt = own->msg_count;
    uint32_t total = (uint32_t)gsp_align_up((uint64_t)GSP_MSG_ELEM_HDR_SIZE + rpc_len, GSP_PAGE_SIZE);
    uint32_t pages = total / GSP_PAGE_SIZE;
    if (pages < 1 || pages > GSP_MAX_MSG_PAGES || pages >= cnt)
        return gsp_fail(g, GSP_ERR_ARG, "RPC message too large for queue");
    uint8_t *tmp = kmalloc(total);
    if (!tmp) return gsp_fail(g, GSP_ERR_NOMEM, "out of memory for RPC message");
    memset(tmp, 0, total);
    uint32_t seq = status_queue ? g->msgq_seq++ : g->cmdq_seq++;
    wr32(tmp + 36, seq);            /* sequence */
    wr32(tmp + 40, pages);          /* elem_count */
    memcpy(tmp + GSP_MSG_ELEM_HDR_SIZE, rpc, rpc_len);
    uint64_t sum = 0;
    for (uint32_t i = 0; i < total; i += 8) sum ^= rd64(tmp + i);
    wr32(tmp + 32, (uint32_t)(sum >> 32) ^ (uint32_t)sum);

    uint32_t wptr = own->write_ptr;
    uint32_t rptr = other->read_ptr;
    if (wptr >= cnt || rptr >= cnt) {
        kfree(tmp);
        return gsp_fail(g, GSP_ERR_HW, "queue pointer out of range");
    }
    uint32_t free_slots = rptr + cnt - wptr - 1;
    if (free_slots >= cnt) free_slots -= cnt;
    if (free_slots < pages) {
        kfree(tmp);
        return gsp_fail(g, GSP_ERR_AGAIN, "GSP queue is full");
    }
    uint8_t *entries = (uint8_t *)own + own->entry_off;
    for (uint32_t p = 0; p < pages; p++) {
        uint32_t slot = (wptr + p) % cnt;
        memcpy(entries + (size_t)slot * own->msg_size, tmp + (size_t)p * GSP_PAGE_SIZE, GSP_PAGE_SIZE);
    }
    barrier();
    own->write_ptr = (wptr + pages) % cnt;
    barrier();
    kfree(tmp);
    return GSP_OK;
}

static gsp_err_t queue_pop(gsp_state_t *g, bool status_queue, uint8_t *out, uint32_t cap, uint32_t *out_len) {
    if (!g || !g->prepared || !out_len) return GSP_ERR_ARG;
    *out_len = 0;
    gsp_queue_hdr_t *own = queue_hdr(g, status_queue);
    gsp_queue_hdr_t *other = queue_hdr(g, !status_queue);
    if (!own || !other || own->msg_size != GSP_QUEUE_MSG_SIZE || own->entry_off != GSP_PAGE_SIZE ||
        own->msg_count == 0 || own->msg_count > 64)
        return gsp_fail(g, GSP_ERR_HW, "bad shared queue header");
    uint32_t cnt = own->msg_count;
    uint32_t wptr = own->write_ptr;
    uint32_t rptr = other->read_ptr;
    if (wptr >= cnt || rptr >= cnt) return gsp_fail(g, GSP_ERR_HW, "queue pointer out of range");
    if (rptr == wptr) return GSP_ERR_AGAIN;
    barrier();
    uint8_t *entries = (uint8_t *)own + own->entry_off;
    uint8_t *first = entries + (size_t)rptr * own->msg_size;
    uint32_t pages = rd32(first + 40);
    if (pages < 1 || pages > GSP_MAX_MSG_PAGES || pages >= cnt)
        return gsp_fail(g, GSP_ERR_HW, "bad queue element page count");
    /* The RPC header starts after the 48-byte element header. */
    uint32_t rpc_len = rd32(first + GSP_MSG_ELEM_HDR_SIZE + 8);
    uint32_t max_rpc = pages * GSP_PAGE_SIZE - GSP_MSG_ELEM_HDR_SIZE;
    if (rpc_len < GSP_RPC_HDR_SIZE || rpc_len > max_rpc)
        return gsp_fail(g, GSP_ERR_HW, "bad RPC length in queue element");
    if (!out || rpc_len > cap) return GSP_ERR_ARG;
    /* Copy page by page, starting 48 bytes into the first page. */
    uint32_t copied = 0, slot = rptr, off = GSP_MSG_ELEM_HDR_SIZE;
    while (copied < rpc_len) {
        uint32_t n = GSP_PAGE_SIZE - off;
        if (n > rpc_len - copied) n = rpc_len - copied;
        memcpy(out + copied, entries + (size_t)slot * own->msg_size + off, n);
        copied += n;
        slot = (slot + 1) % cnt;
        off = 0;
    }
    barrier();
    other->read_ptr = (rptr + pages) % cnt;
    barrier();
    *out_len = rpc_len;
    return GSP_OK;
}

gsp_err_t gsp_queue_push(gsp_state_t *g, bool status_queue, const uint8_t *rpc, uint32_t rpc_len) {
    return queue_push(g, status_queue, rpc, rpc_len);
}

gsp_err_t gsp_queue_pop(gsp_state_t *g, bool status_queue, uint8_t *out, uint32_t cap, uint32_t *out_len) {
    return queue_pop(g, status_queue, out, cap, out_len);
}

static void gsp_doorbell(gsp_state_t *g) {
    if (!g || g->cfg.dry_run || !g->ops.mmio_write) return;
    g->ops.mmio_write(g->ops.ctx, GSP_FALCON_BAR0_OFF + GSP_FALCON_REG_DOORBELL, 0);
}

static gsp_err_t rpc_send_built(gsp_state_t *g, uint32_t fn, const void *payload, uint32_t payload_size, uint32_t seq) {
    if (payload_size > GSP_MAX_RPC_SIZE - GSP_RPC_HDR_SIZE) return gsp_fail(g, GSP_ERR_ARG, "RPC payload too large");
    uint32_t total = GSP_RPC_HDR_SIZE + payload_size;
    uint8_t *buf = kmalloc(total);
    if (!buf) return gsp_fail(g, GSP_ERR_NOMEM, "out of memory for RPC");
    uint32_t built = gsp_rpc_build(buf, total, fn, payload, payload_size, seq);
    if (!built) {
        kfree(buf);
        return gsp_fail(g, GSP_ERR_ARG, "cannot build RPC");
    }
    gsp_err_t err = queue_push(g, false, buf, built);
    kfree(buf);
    if (err != GSP_OK) return err;
    gsp_doorbell(g);
    return GSP_OK;
}

gsp_err_t gsp_rpc_push_async(gsp_state_t *g, uint32_t fn, const void *payload, uint32_t payload_size) {
    if (!g || !g->prepared) return GSP_ERR_ARG;
    return rpc_send_built(g, fn, payload, payload_size, 0);
}

gsp_err_t gsp_rpc_transact(gsp_state_t *g, uint32_t fn, const void *payload, uint32_t payload_size,
                           void *reply, uint32_t reply_cap, uint32_t *reply_len) {
    if (!g || !g->prepared) return GSP_ERR_ARG;
    if (reply_len) *reply_len = 0;
    gsp_err_t err = rpc_send_built(g, fn, payload, payload_size, g->rpc_seq++);
    if (err != GSP_OK) return err;
    uint8_t *buf = kmalloc(GSP_MAX_RPC_SIZE);
    if (!buf) return gsp_fail(g, GSP_ERR_NOMEM, "out of memory for RPC reply");
    uint32_t polls = g->cfg.rpc_timeout_polls ? g->cfg.rpc_timeout_polls : 1000;
    for (uint32_t i = 0; i < polls; i++) {
        uint32_t len = 0;
        gsp_err_t r = queue_pop(g, true, buf, GSP_MAX_RPC_SIZE, &len);
        if (r == GSP_OK) {
            if (len < GSP_RPC_HDR_SIZE) { kfree(buf); return gsp_fail(g, GSP_ERR_HW, "short RPC reply"); }
            uint32_t hlen = rd32(buf + 8);
            uint32_t hfn = rd32(buf + 12);
            uint32_t res = rd32(buf + 16);
            if (hlen < GSP_RPC_HDR_SIZE || hlen > len) {
                kfree(buf);
                return gsp_fail(g, GSP_ERR_HW, "RPC reply length is invalid");
            }
            if (res != 0) {
                char msg[96];
                snprintf(msg, sizeof msg, "GSP RPC fn %u failed with status 0x%x", hfn, res);
                if (reply_len) *reply_len = 0;
                kfree(buf);
                return gsp_fail(g, GSP_ERR_RPC, msg);
            }
            if (hfn == fn) {
                uint32_t plen = hlen - GSP_RPC_HDR_SIZE;
                if (reply && plen > reply_cap) { kfree(buf); return gsp_fail(g, GSP_ERR_ARG, "RPC reply buffer too small"); }
                if (reply && plen) memcpy(reply, buf + GSP_RPC_HDR_SIZE, plen);
                if (reply_len) *reply_len = plen;
                kfree(buf);
                return GSP_OK;
            }
            /* Event or unrelated RPC: ignore and keep polling. */
            continue;
        }
        if (r != GSP_ERR_AGAIN) { kfree(buf); return r; }
        if (g->ops.delay_ms) g->ops.delay_ms(g->ops.ctx, 1);
    }
    kfree(buf);
    return gsp_fail(g, GSP_ERR_TIMEOUT, "timed out waiting for GSP RPC reply");
}

/* ---------------- preparation / layout ---------------- */

static gsp_err_t dma_add(gsp_state_t *g, size_t size, size_t align, uint8_t **virt, uint64_t *phys) {
    if (!g || !virt || !phys || !size) return GSP_ERR_ARG;
    if (g->ndma >= GSP_MAX_DMA_BUFS) return gsp_fail(g, GSP_ERR_NOMEM, "too many GSP DMA buffers");
    if (!g->ops.dma_alloc) return gsp_fail(g, GSP_ERR_UNSUPPORTED_STAGE, "no DMA allocator");
    void *v = NULL; uint64_t p = 0;
    if (!g->ops.dma_alloc(g->ops.ctx, size, align, &v, &p) || !v || !p)
        return gsp_fail(g, GSP_ERR_NOMEM, "GSP DMA allocation failed");
    memset(v, 0, size);
    g->dma[g->ndma].virt = v; g->dma[g->ndma].phys = p; g->dma[g->ndma].size = size;
    g->ndma++;
    *virt = v; *phys = p;
    return GSP_OK;
}

gsp_err_t gsp_prepare(gsp_state_t *g, const gsp_config_t *cfg, const gsp_ops_t *ops,
                      const gsp_fw_io_t *fwio, const gsp_fw_search_t *search) {
    if (!g || !cfg || !ops || !fwio) return GSP_ERR_ARG;
    memset(g, 0, sizeof *g);
    g->cfg = *cfg;
    g->ops = *ops;
    g->fwio = *fwio;
    if (!g->cfg.rpc_timeout_polls) g->cfg.rpc_timeout_polls = 1000;
    snprintf(g->stage, sizeof g->stage, "prepare");

    const gsp_chip_t *chip = gsp_chip_for_device(cfg->device);
    if (!chip) return gsp_fail(g, GSP_ERR_UNSUPPORTED_GPU, "NVIDIA GPU is not in the GSP chip table");
    g->chip = *chip; g->have_chip = true;
    if (chip->family == GSP_FAMILY_NEWER)
        return gsp_fail(g, GSP_ERR_UNSUPPORTED_STAGE, "Hopper/Blackwell FSP/FMC GSP flow is not implemented");

    gsp_err_t err = gsp_fw_load(&g->fwio, search, cfg->device, &g->fw);
    if (err != GSP_OK) {
        if (err == GSP_ERR_NO_FW) {
            char msg[192];
            snprintf(msg, sizeof msg, "GSP firmware not found (%s)", g->fw.missing[0] ? g->fw.missing : "no matching files");
            return gsp_fail(g, GSP_ERR_NO_FW, msg);
        }
        return gsp_fail(g, err, err == GSP_ERR_FW_INVALID ? "GSP firmware validation failed" : "cannot load GSP firmware");
    }
    gsp_log(g, "gsp: firmware %s for %s (%u bytes RM image, %u bytes signature)", g->fw.version, g->fw.chip_used,
            (unsigned)g->fw.fwimage_size, (unsigned)g->fw.sig_size);

    uint64_t fb_size = cfg->fb_size;
    if (!fb_size) {
        err = gsp_fb_size_read(g, &fb_size);
        if (err != GSP_OK) {
            gsp_release(g);
            return gsp_fail(g, err == GSP_ERR_HW ? GSP_ERR_HW : GSP_ERR_NO_DEVICE, "cannot determine FB size");
        }
    }
    if (fb_size < 0x200000) { gsp_release(g); return gsp_fail(g, GSP_ERR_ARG, "FB size is too small for a GSP layout"); }
    uint64_t vga_addr = 0;
    err = gsp_vga_workspace_addr(g, fb_size, &vga_addr);
    if (err != GSP_OK) { gsp_release(g); return gsp_fail(g, GSP_ERR_HW, "cannot determine VGA workspace address"); }

    gsp_layout_t *L = &g->layout;
    L->fb_size = fb_size;
    L->vga_workspace_offset = vga_addr;
    L->vga_workspace_size = fb_size - vga_addr;
    uint64_t bios_addr = vga_addr;
    uint64_t frts_size = chip->family == GSP_FAMILY_GA100 ? 0 : 0x100000u;
    uint64_t bios_end = gsp_align_down(bios_addr, 0x20000u);
    if (bios_end < frts_size + 0x20000u) { gsp_release(g); return gsp_fail(g, GSP_ERR_ARG, "FB is too small for FRTS"); }
    uint64_t frts_offset = bios_end - frts_size;
    uint64_t boot_size = g->fw.bootloader.data_size;
    if (!boot_size) { gsp_release(g); return gsp_fail(g, GSP_ERR_FW_INVALID, "bootloader data is empty"); }
    if (frts_offset < boot_size) { gsp_release(g); return gsp_fail(g, GSP_ERR_ARG, "FB is too small for the GSP bootloader"); }
    uint64_t boot_offset = gsp_align_down(frts_offset - boot_size, 0x1000u);
    if (boot_offset < g->fw.fwimage_size) { gsp_release(g); return gsp_fail(g, GSP_ERR_ARG, "FB is too small for the GSP image"); }
    uint64_t elf_offset = gsp_align_down(boot_offset - g->fw.fwimage_size, 0x10000u);
    uint64_t fb_gb = (fb_size + (1ull << 30) - 1) >> 30;
    uint64_t base_size = cfg->wpr_base_size ? cfg->wpr_base_size : (8ull << 20);
    uint64_t heap_want = (uint64_t)cfg->wpr_os_carveout_size + base_size +
                         gsp_align_up((uint64_t)96 * 1024 * fb_gb, 1ull << 20) +
                         gsp_align_up((uint64_t)48 * 1024 * 2048, 1ull << 20);
    if (heap_want < cfg->wpr_heap_size_min) heap_want = cfg->wpr_heap_size_min;
    if (elf_offset < heap_want + (1ull << 20)) { gsp_release(g); return gsp_fail(g, GSP_ERR_ARG, "FB is too small for the GSP heap"); }
    uint64_t heap_addr_aligned = gsp_align_down(elf_offset - heap_want, 1ull << 20);
    uint64_t heap_size = gsp_align_down(elf_offset - heap_addr_aligned, 1ull << 20);
    if (heap_addr_aligned < (1ull << 20)) { gsp_release(g); return gsp_fail(g, GSP_ERR_ARG, "FB is too small for WPR"); }
    uint64_t wpr_start = gsp_align_down(heap_addr_aligned - GSP_WPR_META_SIZE, 1ull << 20);
    if (wpr_start < (1ull << 20)) { gsp_release(g); return gsp_fail(g, GSP_ERR_ARG, "FB is too small for the non-WPR heap"); }
    uint64_t non_wpr_offset = wpr_start - (1ull << 20);

    L->gsp_fw_wpr_end = gsp_align_down(bios_addr, 0x20000u);
    L->frts_offset = frts_offset; L->frts_size = frts_size;
    L->boot_bin_offset = boot_offset;
    L->gsp_fw_offset = elf_offset;
    L->heap_offset = heap_addr_aligned; L->heap_size = heap_size;
    L->gsp_fw_wpr_start = wpr_start;
    L->non_wpr_heap_offset = non_wpr_offset; L->non_wpr_heap_size = 1ull << 20;
    L->gsp_fw_rsvd_start = non_wpr_offset;
    L->boot_fw_size = (uint32_t)boot_size;
    L->boot_code_offset = g->fw.bootloader.monitor_code_offset;
    L->boot_data_offset = g->fw.bootloader.monitor_data_offset;
    L->boot_manifest_offset = g->fw.bootloader.manifest_offset;
    L->boot_app_version = g->fw.bootloader.app_version;

    /* DMA buffers. */
    size_t fw_alloc = (size_t)gsp_align_up(g->fw.fwimage_size, GSP_PAGE_SIZE);
    size_t sig_alloc = (size_t)gsp_align_up(g->fw.sig_size, 256);
    if (!fw_alloc || !sig_alloc) { gsp_release(g); return gsp_fail(g, GSP_ERR_FW_INVALID, "empty firmware sections"); }
    gsp_err_t derr;
    if ((derr = dma_add(g, fw_alloc, GSP_PAGE_SIZE, &g->fwimage, &L->fw_phys)) != GSP_OK) { gsp_release(g); return derr; }
    memcpy(g->fwimage, g->fw.fwimage, g->fw.fwimage_size);
    if (dma_add(g, sig_alloc, 256, &g->sig, &L->sig_phys) != GSP_OK) { gsp_release(g); return GSP_ERR_NOMEM; }
    memcpy(g->sig, g->fw.sig, g->fw.sig_size);
    L->sig_size = (uint32_t)sig_alloc;

    L->radix3_lvl2_pages = (uint32_t)(fw_alloc / GSP_PAGE_SIZE);
    L->radix3_lvl2_size = (uint32_t)gsp_align_up((uint64_t)L->radix3_lvl2_pages * 8, GSP_PAGE_SIZE);
    if (dma_add(g, GSP_PAGE_SIZE, GSP_PAGE_SIZE, &g->radix3_lvl0, &L->radix3_lvl0_phys) != GSP_OK ||
        dma_add(g, GSP_PAGE_SIZE, GSP_PAGE_SIZE, &g->radix3_lvl1, &L->radix3_lvl1_phys) != GSP_OK ||
        dma_add(g, L->radix3_lvl2_size, GSP_PAGE_SIZE, &g->radix3_lvl2, &L->radix3_lvl2_phys) != GSP_OK)
        { gsp_release(g); return GSP_ERR_NOMEM; }
    uint64_t *l0 = (uint64_t *)g->radix3_lvl0, *l1 = (uint64_t *)g->radix3_lvl1, *l2 = (uint64_t *)g->radix3_lvl2;
    l0[0] = L->radix3_lvl1_phys;
    for (uint32_t p = 0; p < L->radix3_lvl2_size / GSP_PAGE_SIZE; p++)
        l1[p] = L->radix3_lvl2_phys + (uint64_t)p * GSP_PAGE_SIZE;
    for (uint32_t p = 0; p < L->radix3_lvl2_pages; p++)
        l2[p] = L->fw_phys + (uint64_t)p * GSP_PAGE_SIZE;

    if (dma_add(g, boot_size, GSP_PAGE_SIZE, &g->boot_fw, &L->boot_fw_phys) != GSP_OK) { gsp_release(g); return GSP_ERR_NOMEM; }
    memcpy(g->boot_fw, g->fw.bootloader.data, boot_size);

    if (dma_add(g, GSP_PAGE_SIZE, GSP_PAGE_SIZE, &g->libos, &L->libos_phys) != GSP_OK) { gsp_release(g); return GSP_ERR_NOMEM; }
    if (dma_add(g, 0x10000, GSP_PAGE_SIZE, &g->loginit, &L->loginit_phys) != GSP_OK ||
        dma_add(g, 0x10000, GSP_PAGE_SIZE, &g->logintr, &L->logintr_phys) != GSP_OK ||
        dma_add(g, 0x10000, GSP_PAGE_SIZE, &g->logrm, &L->logrm_phys) != GSP_OK)
        { gsp_release(g); return GSP_ERR_NOMEM; }
    gsp_libos_region_t *regions = (gsp_libos_region_t *)g->libos;
    regions[0].id8 = gsp_libos_id8("LOGINIT"); regions[0].pa = L->loginit_phys; regions[0].size = 0x10000; regions[0].kind = 1; regions[0].loc = 1;
    regions[1].id8 = gsp_libos_id8("LOGINTR"); regions[1].pa = L->logintr_phys; regions[1].size = 0x10000; regions[1].kind = 1; regions[1].loc = 1;
    regions[2].id8 = gsp_libos_id8("LOGRM"); regions[2].pa = L->logrm_phys; regions[2].size = 0x10000; regions[2].kind = 1; regions[2].loc = 1;
    regions[3].id8 = gsp_libos_id8("RMARGS"); regions[3].size = GSP_PAGE_SIZE; regions[3].kind = 1; regions[3].loc = 1;
    uint8_t *logs[3] = { g->loginit, g->logintr, g->logrm };
    uint64_t log_phys[3] = { L->loginit_phys, L->logintr_phys, L->logrm_phys };
    for (int i = 0; i < 3; i++) {
        uint64_t *ptes = (uint64_t *)logs[i] + 1;   /* first u64 is the put pointer */
        for (uint32_t p = 0; p < 0x10000u / GSP_PAGE_SIZE; p++) ptes[p] = log_phys[i] + (uint64_t)p * GSP_PAGE_SIZE;
    }

    L->shm_ptes = GSP_SHARED_PTES;
    L->shm_size = GSP_PAGE_SIZE + GSP_QUEUE_SIZE * 2;
    L->cmdq_offset = GSP_PAGE_SIZE;
    L->msgq_offset = GSP_PAGE_SIZE + GSP_QUEUE_SIZE;
    if (dma_add(g, L->shm_size, GSP_PAGE_SIZE, &g->shm, &L->shm_phys) != GSP_OK) { gsp_release(g); return GSP_ERR_NOMEM; }
    for (uint32_t i = 0; i < L->shm_ptes; i++) ((uint64_t *)g->shm)[i] = L->shm_phys + (uint64_t)i * GSP_PAGE_SIZE;
    gsp_queue_hdr_t *cq = (gsp_queue_hdr_t *)(g->shm + L->cmdq_offset);
    gsp_queue_hdr_t *mq = (gsp_queue_hdr_t *)(g->shm + L->msgq_offset);
    cq->version = 0; cq->size = GSP_QUEUE_SIZE; cq->msg_size = GSP_QUEUE_MSG_SIZE; cq->msg_count = GSP_QUEUE_MSG_COUNT;
    cq->write_ptr = 0; cq->flags = 1; cq->rx_hdr_off = 32; cq->entry_off = GSP_PAGE_SIZE; cq->read_ptr = 0;
    mq->version = 0; mq->size = GSP_QUEUE_SIZE; mq->msg_size = GSP_QUEUE_MSG_SIZE; mq->msg_count = GSP_QUEUE_MSG_COUNT;
    mq->write_ptr = 0; mq->flags = 1; mq->rx_hdr_off = 32; mq->entry_off = GSP_PAGE_SIZE; mq->read_ptr = 0;

    if (dma_add(g, GSP_PAGE_SIZE, GSP_PAGE_SIZE, &g->rmargs, &L->rmargs_phys) != GSP_OK) { gsp_release(g); return GSP_ERR_NOMEM; }
    L->rmargs_size = GSP_PAGE_SIZE;
    regions[3].pa = L->rmargs_phys;
    if (g->fw.version_id == 2) {
        gsp_args_570_t *a = (gsp_args_570_t *)g->rmargs;
        a->shared_mem_phys = L->shm_phys; a->page_table_entries = L->shm_ptes;
        a->cmd_queue_offset = L->cmdq_offset; a->stat_queue_offset = L->msgq_offset;
        a->dmem_stack = 1;
    } else {
        gsp_args_535_t *a = (gsp_args_535_t *)g->rmargs;
        a->shared_mem_phys = L->shm_phys; a->page_table_entries = L->shm_ptes;
        a->cmd_queue_offset = L->cmdq_offset; a->stat_queue_offset = L->msgq_offset;
    }

    if (dma_add(g, GSP_PAGE_SIZE, GSP_PAGE_SIZE, &g->wpr_meta, &L->wpr_meta_phys) != GSP_OK) { gsp_release(g); return GSP_ERR_NOMEM; }
    gsp_wpr_meta_t *m = (gsp_wpr_meta_t *)g->wpr_meta;
    m->magic = GSP_WPR_META_MAGIC; m->revision = GSP_WPR_META_REVISION;
    m->radix3_elf_addr = L->radix3_lvl0_phys; m->radix3_elf_size = g->fw.fwimage_size;
    m->bootloader_addr = L->boot_fw_phys; m->bootloader_size = boot_size;
    m->bootloader_code_offset = g->fw.bootloader.monitor_code_offset;
    m->bootloader_data_offset = g->fw.bootloader.monitor_data_offset;
    m->bootloader_manifest_offset = g->fw.bootloader.manifest_offset;
    m->signature_addr = L->sig_phys; m->signature_size = L->sig_size;
    m->reserved_start = L->gsp_fw_rsvd_start;
    m->non_wpr_heap_offset = L->non_wpr_heap_offset; m->non_wpr_heap_size = L->non_wpr_heap_size;
    m->wpr_start = L->gsp_fw_wpr_start;
    m->heap_offset = L->heap_offset; m->heap_size = L->heap_size;
    m->gsp_fw_offset = L->gsp_fw_offset; m->boot_bin_offset = L->boot_bin_offset;
    m->frts_offset = L->frts_offset; m->frts_size = L->frts_size;
    m->wpr_end = L->gsp_fw_wpr_end; m->fb_size = fb_size;
    m->vga_workspace_offset = L->vga_workspace_offset; m->vga_workspace_size = L->vga_workspace_size;
    m->boot_count = cfg->boot_count;
    g->prepared = true;
    snprintf(g->stage, sizeof g->stage, "prepared");
    gsp_log(g, "gsp: layout ready: fb=%llu MiB WPR 0x%llx-0x%llx heap 0x%llx+0x%llx FRTS 0x%llx+0x%llx",
            (unsigned long long)(fb_size >> 20), (unsigned long long)L->gsp_fw_wpr_start,
            (unsigned long long)L->gsp_fw_wpr_end, (unsigned long long)L->heap_offset,
            (unsigned long long)L->heap_size, (unsigned long long)L->frts_offset, (unsigned long long)L->frts_size);
    return GSP_OK;
}

void gsp_release(gsp_state_t *g) {
    if (!g) return;
    for (int i = g->ndma - 1; i >= 0; i--) {
        if (g->ops.dma_free && g->dma[i].virt)
            g->ops.dma_free(g->ops.ctx, g->dma[i].virt, g->dma[i].size, g->dma[i].phys);
        g->dma[i].virt = NULL; g->dma[i].phys = 0; g->dma[i].size = 0;
    }
    g->ndma = 0;
    if (g->fwio.free) gsp_fw_free(&g->fwio, &g->fw);
    else memset(&g->fw, 0, sizeof g->fw);
    g->fwimage = g->sig = g->radix3_lvl0 = g->radix3_lvl1 = g->radix3_lvl2 = NULL;
    g->boot_fw = g->libos = g->loginit = g->logintr = g->logrm = g->shm = g->rmargs = g->wpr_meta = NULL;
    g->prepared = false; g->booted = false;
}

/* ---------------- boot stages ---------------- */

static gsp_err_t wait_init_done(gsp_state_t *g) {
    uint8_t *buf = kmalloc(GSP_MAX_RPC_SIZE);
    if (!buf) return gsp_fail(g, GSP_ERR_NOMEM, "out of memory waiting for GSP init");
    uint32_t polls = g->cfg.rpc_timeout_polls ? g->cfg.rpc_timeout_polls : 1000;
    for (uint32_t i = 0; i < polls; i++) {
        uint32_t len = 0;
        gsp_err_t r = queue_pop(g, true, buf, GSP_MAX_RPC_SIZE, &len);
        if (r == GSP_OK) {
            if (len >= GSP_RPC_HDR_SIZE) {
                uint32_t hlen = rd32(buf + 8), hfn = rd32(buf + 12), res = rd32(buf + 16);
                if (hlen >= GSP_RPC_HDR_SIZE && hlen <= len && res != 0) {
                    char msg[96];
                    snprintf(msg, sizeof msg, "GSP RPC event %u failed with status 0x%x", hfn, res);
                    kfree(buf);
                    return gsp_fail(g, GSP_ERR_RPC, msg);
                }
                if (hfn == GSP_EVENT_GSP_INIT_DONE) { kfree(buf); return GSP_OK; }
            }
            continue;
        }
        if (r != GSP_ERR_AGAIN) { kfree(buf); return r; }
        if (g->ops.delay_ms) g->ops.delay_ms(g->ops.ctx, 1);
    }
    kfree(buf);
    return gsp_fail(g, GSP_ERR_TIMEOUT, "timed out waiting for GSP_INIT_DONE");
}

gsp_err_t gsp_boot(gsp_state_t *g) {
    if (!g || !g->prepared) return GSP_ERR_ARG;
    if (g->cfg.dry_run) return gsp_fail(g, GSP_ERR_DRY_RUN, "GSP boot requested in dry-run mode");
    if (!g->have_chip || g->chip.family == GSP_FAMILY_NEWER)
        return gsp_fail(g, GSP_ERR_UNSUPPORTED_GPU, "GSP boot unsupported for this GPU family");
    snprintf(g->stage, sizeof g->stage, "boot");
    /* Check the required hardware-stage hooks before touching MMIO or the queues. */
    if (g->layout.frts_size && !g->ops.fwsec_frts)
        return gsp_fail(g, GSP_ERR_UNSUPPORTED_STAGE, "FWsec-FRTS stage is not implemented on this backend");
    if (!g->ops.falcon_reset)
        return gsp_fail(g, GSP_ERR_UNSUPPORTED_STAGE, "GSP Falcon reset/select stage is not implemented on this backend");
    if (!g->ops.sec2_booter_load)
        return gsp_fail(g, GSP_ERR_UNSUPPORTED_STAGE, "SEC2 booter load stage is not implemented on this backend");

    if (g->layout.frts_size) {
        g->frts_called++;
        gsp_err_t err = g->ops.fwsec_frts(g->ops.ctx, g);
        if (err != GSP_OK) return gsp_fail(g, err, "FWsec-FRTS boot stage failed");
    }

    g->falcon_called++;
    gsp_err_t err = g->ops.falcon_reset(g->ops.ctx, g);
    if (err != GSP_OK) return gsp_fail(g, err, "GSP Falcon reset/select stage failed");

    uint8_t reg[256];
    uint32_t reg_len = gsp_registry_build(reg, sizeof reg, (int)g->fw.version_id);
    if (!reg_len) return gsp_fail(g, GSP_ERR_NOMEM, "cannot build GSP registry table");
    err = gsp_rpc_push_async(g, GSP_FN_SET_REGISTRY, reg, reg_len);
    if (err != GSP_OK) return err;

    g->booter_called++;
    err = g->ops.sec2_booter_load(g->ops.ctx, g);
    if (err != GSP_OK) return gsp_fail(g, err, "SEC2 booter load stage failed");

    if (g->ops.mmio_write)
        g->ops.mmio_write(g->ops.ctx, GSP_FALCON_BAR0_OFF + GSP_FALCON_REG_APP_VER, g->layout.boot_app_version);

    err = wait_init_done(g);
    if (err != GSP_OK) return err;
    if (g->ops.rm_init) {
        g->rm_init_called++;
        err = g->ops.rm_init(g->ops.ctx, g);
        if (err != GSP_OK) return gsp_fail(g, err, "GSP-RM initialization RPC stage failed");
    }
    g->booted = true;
    snprintf(g->stage, sizeof g->stage, "init_done");
    gsp_log(g, "gsp: GSP-RM reported GSP_INIT_DONE (host-side mock/core path; physical validation still required)");
    return GSP_OK;
}

const char *gsp_state_stage(const gsp_state_t *g) {
    if (!g) return "none";
    return g->stage[0] ? g->stage : "idle";
}

void gsp_diagnose(const gsp_state_t *g, char *out, size_t cap) {
    if (!out || !cap) return;
    if (!g || !g->have_chip) {
        snprintf(out, cap, "GSP: not prepared");
        return;
    }
    if (!g->prepared) {
        snprintf(out, cap, "GSP %s (%s): not prepared (%s: %s)", g->fw.version[0] ? g->fw.version : "?",
                 g->chip.chip, gsp_err_name(GSP_ERR_NO_FW), g->last_error[0] ? g->last_error : "not attempted");
        return;
    }
    const gsp_layout_t *L = &g->layout;
    snprintf(out, cap,
             "GSP %s/%s (%s) firmware %s: RM image %u B, signature %u B, bootloader %u B (app 0x%x, monitor code/data 0x%x/0x%x), "
             "booter fuse=%u engine=0x%x ucode=%u; FB %llu MiB, WPR 0x%llx-0x%llx heap 0x%llx+0x%llx FRTS 0x%llx+0x%llx, "
             "shared queues %u slots (%u PTEs), rmargs %u B; stage=%s%s%s; NVIDIA-signed blobs loaded into RAM only by diagnostics "
             "(hardware boot still needs VBIOS/FWSEC + SEC2 booter)",
             g->fw.version[0] ? g->fw.version : "?", g->fw.chip_used, gsp_family_name(g->chip.family),
             g->fw.version[0] ? g->fw.version : "?",
             (unsigned)g->fw.fwimage_size, (unsigned)g->fw.sig_size, (unsigned)L->boot_fw_size,
             (unsigned)L->boot_app_version, (unsigned)L->boot_code_offset, (unsigned)L->boot_data_offset,
             (unsigned)g->fw.booter_load.meta[0], (unsigned)g->fw.booter_load.meta[1], (unsigned)g->fw.booter_load.meta[2],
             (unsigned long long)(L->fb_size >> 20), (unsigned long long)L->gsp_fw_wpr_start,
             (unsigned long long)L->gsp_fw_wpr_end, (unsigned long long)L->heap_offset,
             (unsigned long long)L->heap_size, (unsigned long long)L->frts_offset,
             (unsigned long long)L->frts_size, GSP_QUEUE_MSG_COUNT, L->shm_ptes,
             (unsigned)(g->fw.version_id == 2 ? sizeof(gsp_args_570_t) : sizeof(gsp_args_535_t)),
             gsp_state_stage(g), g->booted ? " (booted)" : "", g->cfg.dry_run ? " [dry-run]" : "");
}
