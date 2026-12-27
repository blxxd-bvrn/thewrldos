/* Kernel glue between the Nouveau probe and the GSP firmware core.
 * Only explicit nouveau=gsp / nouveau=gspdiag / nouveau=gspbootpre boot
 * options reach this file; the default probe path stays read-only. */
#include "kernel.h"
#include "fs.h"
#include "gsp.h"
#include "gsp_hw.h"
#include "nouveau.h"
#include "nouveau_internal.h"

static gsp_state_t g_state;
static char g_status[320] = "GSP firmware not attempted";
static char g_summary[200] = "not active";
static char g_report[768] = "GSP firmware not attempted";

static uint32_t real_mmio_read(void *ctx, uint32_t off) { (void)ctx; return nouveau_mmio_read(off); }
static void real_mmio_write(void *ctx, uint32_t off, uint32_t val) { (void)ctx; nouveau_mmio_write(off, val); }

static bool real_dma_alloc(void *ctx, size_t size, size_t align, void **virt, uint64_t *phys) {
    (void)ctx;
    if (!size || size > (128u << 20)) return false;
    if (align < 16) align = 16;
    if (align & (align - 1)) align = 4096;
    void *v = kmalloc_aligned_low(size, align);
    if (!v) return false;
    *virt = v;
    *phys = (uint64_t)(uintptr_t)v;     /* kernel memory is identity-mapped */
    return true;
}
static void real_dma_free(void *ctx, void *virt, size_t size, uint64_t phys) {
    (void)ctx; (void)size; (void)phys;
    kfree_aligned(virt);
}

static bool real_fw_read(void *ctx, const char *path, uint8_t **data, size_t *size) {
    (void)ctx;
    if (!path || !data || !size) return false;
    uint32_t n = 0;
    uint8_t *b = vfs_read_file(path, &n);
    if (!b) return false;
    *data = b;
    *size = n;
    return true;
}
static void real_fw_free(void *ctx, uint8_t *data) { (void)ctx; if (data) kfree(data); }

static void real_log(void *ctx, const char *fmt, ...) {
    (void)ctx;
    char b[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(b, sizeof b, fmt, ap);
    va_end(ap);
    klog("%s", b);
}
static void real_delay_ms(void *ctx, uint32_t ms) { (void)ctx; sleep_ms(ms); }

static void gsp_backend_setup(uint16_t device, bool dry_run, const pci_dev_t *p,
                              gsp_config_t *cfg, gsp_ops_t *ops,
                              gsp_fw_io_t *fwio, gsp_fw_search_t *search) {
    memset(cfg, 0, sizeof *cfg);
    cfg->device = device;
    cfg->bar0_phys = nouveau_bar0_physical();
    if (p) { cfg->pci_bus = p->bus; cfg->pci_dev = p->dev; cfg->pci_func = p->fn; }
    cfg->dry_run = dry_run;
    cfg->rpc_timeout_polls = 2000;

    memset(ops, 0, sizeof *ops);
    ops->mmio_read = real_mmio_read;
    ops->mmio_write = real_mmio_write;
    ops->dma_alloc = real_dma_alloc;
    ops->dma_free = real_dma_free;
    ops->fw_read = real_fw_read;
    ops->fw_free = real_fw_free;
    ops->log = real_log;
    ops->delay_ms = real_delay_ms;
    ops->fwsec_frts = NULL;         /* VBIOS/FWSEC/FRTS stage not implemented yet */
    ops->falcon_reset = NULL;       /* GSP Falcon reset/select stage not implemented yet */
    ops->sec2_booter_load = NULL;   /* SEC2 booter stage not implemented yet */
    ops->rm_init = NULL;            /* GSP-RM init RPC stage not implemented yet */

    memset(fwio, 0, sizeof *fwio);
    fwio->read = real_fw_read;
    fwio->free = real_fw_free;
    fwio->log = real_log;

    memset(search, 0, sizeof *search);
    search->roots[0] = "C:\\WRLD\\firmware\\";
    search->roots[1] = "C:\\Linux\\lib\\firmware\\";
    search->roots[2] = "C:\\Firmware\\";
    search->root_count = 3;
    gsp_fw_default_versions(search);
}

bool gsp_nouveau_run(uint16_t device, bool diag) {
    if (g_state.prepared) gsp_release(&g_state);
    memset(&g_state, 0, sizeof g_state);
    snprintf(g_status, sizeof g_status, "GSP firmware not loaded");
    snprintf(g_summary, sizeof g_summary, "not active");
    snprintf(g_report, sizeof g_report, "GSP firmware not loaded");

    const pci_dev_t *p = nouveau_pci();
    if (!p) {
        snprintf(g_status, sizeof g_status, "GSP probe failed: PCI device not available");
        return false;
    }

    gsp_config_t cfg;
    gsp_ops_t ops;
    gsp_fw_io_t fwio;
    gsp_fw_search_t search;
    gsp_backend_setup(device, diag, p, &cfg, &ops, &fwio, &search);

    gsp_err_t err = gsp_prepare(&g_state, &cfg, &ops, &fwio, &search);
    if (err != GSP_OK) {
        char errbuf[192];
        snprintf(errbuf, sizeof errbuf, "%s", g_state.last_error[0] ? g_state.last_error : gsp_err_name(err));
        gsp_hw_log_preflight(&g_state);
        if (err == GSP_ERR_NO_FW)
            snprintf(g_status, sizeof g_status, "GSP firmware not found; put NVIDIA-signed firmware under C:\\WRLD\\firmware\\nvidia\\<chip>\\gsp\\ (%s)", errbuf);
        else
            snprintf(g_status, sizeof g_status, "GSP firmware %s: %s", diag ? "diagnostic failed" : "load failed", errbuf);
        snprintf(g_summary, sizeof g_summary, "firmware not loaded; GPU left on the firmware display path");
        snprintf(g_report, sizeof g_report, "%s", g_status);
        if (g_state.prepared) gsp_release(&g_state);
        klog("nouveau: %s", g_status);
        return false;
    }

    gsp_hw_log_preflight(&g_state);

    if (diag) {
        gsp_diagnose(&g_state, g_report, sizeof g_report);
        snprintf(g_status, sizeof g_status, "GSP firmware diagnostic OK (%s %s): blobs validated and boot layout prepared in RAM; "
                 "board preflight logged (read-only); no MMIO writes, no GPU boot, physical validation not performed",
                 g_state.fw.version, g_state.fw.chip_used);
        snprintf(g_summary, sizeof g_summary, "GSP firmware validated (read-only diagnostic; hardware boot not performed)");
        klog("nouveau: %s", g_report);
        klog("nouveau: %s", g_status);
        gsp_release(&g_state);
        return true;
    }

    err = gsp_boot(&g_state);
    if (err != GSP_OK) {
        char errbuf[192];
        snprintf(errbuf, sizeof errbuf, "%s", g_state.last_error[0] ? g_state.last_error : gsp_err_name(err));
        if (err == GSP_ERR_UNSUPPORTED_STAGE) {
            snprintf(g_status, sizeof g_status, "GSP firmware %s for %s loaded and layout prepared; hardware boot stopped: %s "
                     "(no GPU MMIO writes performed; firmware display untouched)", g_state.fw.version, g_state.fw.chip_used, errbuf);
            snprintf(g_summary, sizeof g_summary, "GSP firmware prepared in RAM; hardware boot stages not implemented yet");
        } else {
            snprintf(g_status, sizeof g_status, "GSP boot failed: %s", errbuf);
            snprintf(g_summary, sizeof g_summary, "GSP boot failed; firmware display remains active");
        }
        gsp_diagnose(&g_state, g_report, sizeof g_report);
        klog("nouveau: %s", g_status);
        gsp_release(&g_state);
        return false;
    }

    gsp_diagnose(&g_state, g_report, sizeof g_report);
    snprintf(g_status, sizeof g_status, "GSP boot reached GSP_INIT_DONE (%s %s)", g_state.fw.version, g_state.fw.chip_used);
    snprintf(g_summary, sizeof g_summary, "GSP firmware booted (host backend; physical validation still required)");
    klog("nouveau: %s", g_status);
    gsp_release(&g_state);
    return true;
}

/* Explicit read-only hardware preflight. It loads/validates the firmware bundle
 * if present, reads BOOT/Falcon/FB registers, logs the stage checklist and never
 * writes MMIO or boots the GSP. */
bool gsp_nouveau_preflight(uint16_t device) {
    if (g_state.prepared) gsp_release(&g_state);
    memset(&g_state, 0, sizeof g_state);
    snprintf(g_status, sizeof g_status, "GSP hardware preflight not run");
    snprintf(g_summary, sizeof g_summary, "not active");
    snprintf(g_report, sizeof g_report, "GSP hardware preflight not run");

    const pci_dev_t *p = nouveau_pci();
    if (!p) {
        snprintf(g_status, sizeof g_status, "GSP hardware preflight failed: PCI device not available");
        return false;
    }

    gsp_config_t cfg;
    gsp_ops_t ops;
    gsp_fw_io_t fwio;
    gsp_fw_search_t search;
    gsp_backend_setup(device, true, p, &cfg, &ops, &fwio, &search);

    gsp_err_t prep = gsp_prepare(&g_state, &cfg, &ops, &fwio, &search);
    gsp_hw_preflight_t pf;
    char pf_report[640];
    gsp_err_t pe = gsp_hw_preflight(&g_state, &pf, pf_report, sizeof pf_report);
    gsp_hw_log_preflight(&g_state);
    if (pe == GSP_OK) snprintf(g_report, sizeof g_report, "%s", pf_report);

    if (prep != GSP_OK) {
        char errbuf[192];
        snprintf(errbuf, sizeof errbuf, "%s", g_state.last_error[0] ? g_state.last_error : gsp_err_name(prep));
        if (prep == GSP_ERR_NO_FW)
            snprintf(g_status, sizeof g_status, "GSP hardware preflight (read-only): NVIDIA GSP firmware not found; put signed firmware under C:\\WRLD\\firmware\\nvidia\\<chip>\\gsp\\ (%s)", errbuf);
        else
            snprintf(g_status, sizeof g_status, "GSP hardware preflight (read-only): firmware load failed: %s", errbuf);
        snprintf(g_summary, sizeof g_summary, "firmware not loaded; read-only preflight only; firmware display untouched");
        if (pe == GSP_OK) {
            size_t l = strlen(g_report);
            if (l + 2 < sizeof g_report) snprintf(g_report + l, sizeof g_report - l, "; firmware: %s", errbuf);
        }
        if (g_state.prepared) gsp_release(&g_state);
        klog("nouveau: %s", g_status);
        return false;
    }

    const char *next = pe == GSP_OK ? gsp_hw_next_stage(&pf) : "preflight unavailable";
    snprintf(g_status, sizeof g_status,
             "GSP hardware preflight OK (%s %s): firmware/layout prepared in RAM; next missing stage: %s; "
             "read-only, no MMIO writes, no GPU boot, physical validation not performed",
             g_state.fw.version, g_state.fw.chip_used, next);
    snprintf(g_summary, sizeof g_summary, "GSP hardware preflight only (read-only; no GPU boot; no 3D)");
    klog("nouveau: %s", g_status);
    gsp_release(&g_state);
    return true;
}

const char *gsp_nouveau_status(void) { return g_status; }
const char *gsp_nouveau_summary(void) { return g_summary; }
void gsp_nouveau_report(char *out, size_t cap) {
    if (!out || !cap) return;
    snprintf(out, cap, "%s", g_report);
}
