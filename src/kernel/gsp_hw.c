/* Read-only GSP hardware preflight. No MMIO writes happen here. */
#include "kernel.h"
#include "gsp_hw.h"

static void hw_log(gsp_state_t *g, const char *fmt, ...) {
    if (!g || !g->ops.log) return;
    char b[224];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(b, sizeof b, fmt, ap);
    va_end(ap);
    g->ops.log(g->ops.ctx, "%s", b);
}

static bool layout_ranges_ok(const gsp_state_t *g) {
    if (!g || !g->prepared) return false;
    const gsp_layout_t *L = &g->layout;
    if (L->fb_size < 0x200000ull || !L->boot_fw_size) return false;
    if (L->gsp_fw_wpr_start >= L->gsp_fw_wpr_end || L->gsp_fw_wpr_end > L->fb_size) return false;
    if (L->non_wpr_heap_offset + L->non_wpr_heap_size > L->gsp_fw_wpr_start) return false;
    if (L->heap_offset < L->gsp_fw_wpr_start || L->heap_offset + L->heap_size > L->gsp_fw_wpr_end) return false;
    if (L->frts_size && L->frts_offset + L->frts_size > L->gsp_fw_wpr_end) return false;
    if (L->frts_size && L->frts_offset < L->heap_offset) return false;
    if (L->boot_bin_offset < L->gsp_fw_wpr_start ||
        L->boot_bin_offset + L->boot_fw_size > L->frts_offset) return false;
    if (L->gsp_fw_offset < L->gsp_fw_wpr_start ||
        L->gsp_fw_offset + g->fw.fwimage_size > L->boot_bin_offset) return false;
    return true;
}

gsp_err_t gsp_hw_preflight(gsp_state_t *g, gsp_hw_preflight_t *out, char *report, size_t cap) {
    if (!g || !out) return GSP_ERR_ARG;
    memset(out, 0, sizeof *out);
    if (report && cap) report[0] = 0;
    if (!g->have_chip) {
        if (report && cap) snprintf(report, cap, "GSP hardware preflight: GPU not identified");
        return GSP_ERR_NO_DEVICE;
    }
    out->device = g->chip.device;
    snprintf(out->chip, sizeof out->chip, "%s", g->chip.chip ? g->chip.chip : "?");
    snprintf(out->family, sizeof out->family, "%s", gsp_family_name(g->chip.family));
    if (!g->ops.mmio_read) {
        if (report && cap) snprintf(report, cap, "GSP hardware preflight: MMIO reader unavailable");
        return GSP_ERR_NO_DEVICE;
    }

    /* Every register access below is read-only. */
    out->boot0 = g->ops.mmio_read(g->ops.ctx, GSP_HW_REG_BOOT0);
    out->boot1 = g->ops.mmio_read(g->ops.ctx, GSP_HW_REG_BOOT1);
    out->boot_live = !(out->boot0 == 0xFFFFFFFFu && out->boot1 == 0xFFFFFFFFu);
    out->falcon_app_ver = g->ops.mmio_read(g->ops.ctx, GSP_FALCON_BAR0_OFF + GSP_FALCON_REG_APP_VER);
    out->falcon_doorbell = g->ops.mmio_read(g->ops.ctx, GSP_FALCON_BAR0_OFF + GSP_FALCON_REG_DOORBELL);
    out->fb_reg = g->ops.mmio_read(g->ops.ctx, g->chip.family == GSP_FAMILY_GA10X
                                              ? GSP_FB_REG_GA10X_SIZE : GSP_FB_REG_GP10X_SIZE);
    out->vga_workspace_reg = g->ops.mmio_read(g->ops.ctx, GSP_VGA_WORKSPACE_REG);

    uint64_t fb_size = 0, vga_addr = 0;
    if (gsp_fb_size_read(g, &fb_size) == GSP_OK) {
        out->fb_size = fb_size;
        out->fb_size_valid = true;
    }
    if (out->fb_size_valid && gsp_vga_workspace_addr(g, fb_size, &vga_addr) == GSP_OK) {
        out->vga_workspace = vga_addr;
        out->vga_workspace_valid = true;
    }

    out->firmware_loaded = g->prepared && g->fw.version[0] && g->fw.fwimage_size &&
                           g->fw.bootloader.data_size && g->fw.booter_load.data_size &&
                           g->fw.booter_unload.data_size;
    out->layout_valid = layout_ranges_ok(g);
    if (g->prepared) {
        out->need_frts = g->layout.frts_size != 0;
        out->frts_in_range = !out->need_frts ||
            (g->layout.frts_offset >= g->layout.heap_offset &&
             g->layout.frts_offset + g->layout.frts_size <= g->layout.gsp_fw_wpr_end &&
             g->layout.gsp_fw_wpr_end <= g->layout.fb_size);
        out->wpr_in_range = g->layout.gsp_fw_wpr_start < g->layout.gsp_fw_wpr_end &&
                            g->layout.gsp_fw_wpr_end <= g->layout.fb_size &&
                            g->layout.non_wpr_heap_offset + g->layout.non_wpr_heap_size <= g->layout.gsp_fw_wpr_start;
    }
    out->fwsec_frts_ready = g->ops.fwsec_frts != NULL;
    out->falcon_reset_ready = g->ops.falcon_reset != NULL;
    out->sec2_booter_ready = g->ops.sec2_booter_load != NULL;
    out->rm_init_ready = g->ops.rm_init != NULL;

    if (report && cap) {
        snprintf(report, cap,
                 "GSP-HW preflight %04x %s (%s): BOOT0=%08x BOOT1=%08x live=%u; "
                 "Falcon APP_VER=%08x doorbell=%08x; FB=%llu MiB VGA=%llx; "
                 "firmware=%u layout=%u FRTS=%u; hooks FWsec/FRTS=%u FalconReset=%u SEC2=%u RMInit=%u; next missing=%s",
                 out->device, out->chip, out->family, out->boot0, out->boot1,
                 out->boot_live ? 1u : 0u, out->falcon_app_ver, out->falcon_doorbell,
                 (unsigned long long)(out->fb_size >> 20), (unsigned long long)out->vga_workspace,
                 out->firmware_loaded ? 1u : 0u, out->layout_valid ? 1u : 0u, out->need_frts ? 1u : 0u,
                 out->fwsec_frts_ready ? 1u : 0u, out->falcon_reset_ready ? 1u : 0u,
                 out->sec2_booter_ready ? 1u : 0u, out->rm_init_ready ? 1u : 0u,
                 gsp_hw_next_stage(out));
    }
    return GSP_OK;
}

const char *gsp_hw_next_stage(const gsp_hw_preflight_t *p) {
    if (!p || !p->firmware_loaded) return "firmware bundle/layout";
    if (!p->layout_valid) return "firmware layout bounds";
    if (p->need_frts && !p->fwsec_frts_ready) return "FWsec-FRTS";
    if (!p->falcon_reset_ready) return "GSP Falcon reset/select";
    if (!p->sec2_booter_ready) return "SEC2 booter load";
    if (!p->rm_init_ready) return "GSP-RM init RPCs";
    return "none (all hooks present; hardware validation still required)";
}

void gsp_hw_log_preflight(gsp_state_t *g) {
    gsp_hw_preflight_t p;
    char rep[640];
    gsp_err_t err = gsp_hw_preflight(g, &p, rep, sizeof rep);
    if (err != GSP_OK) {
        hw_log(g, "gsp-hw: read-only preflight unavailable: %s", gsp_err_name(err));
        return;
    }
    hw_log(g, "gsp-hw: preflight %04x %s (%s): BOOT0=%08x BOOT1=%08x live=%u; Falcon APP_VER=%08x doorbell=%08x",
           p.device, p.chip, p.family, p.boot0, p.boot1, p.boot_live ? 1u : 0u,
           p.falcon_app_ver, p.falcon_doorbell);
    hw_log(g, "gsp-hw: FB=%llu MiB (reg %08x) VGA=%llx (reg %08x); firmware=%u layout=%u FRTS=%u in-range=%u WPR-in-range=%u",
           (unsigned long long)(p.fb_size >> 20), p.fb_reg, (unsigned long long)p.vga_workspace,
           p.vga_workspace_reg, p.firmware_loaded ? 1u : 0u, p.layout_valid ? 1u : 0u,
           p.need_frts ? 1u : 0u, p.frts_in_range ? 1u : 0u, p.wpr_in_range ? 1u : 0u);
    hw_log(g, "gsp-hw: hooks FWsec/FRTS=%u FalconReset=%u SEC2Booter=%u RMInit=%u; next missing=%s",
           p.fwsec_frts_ready ? 1u : 0u, p.falcon_reset_ready ? 1u : 0u,
           p.sec2_booter_ready ? 1u : 0u, p.rm_init_ready ? 1u : 0u, gsp_hw_next_stage(&p));
    hw_log(g, "gsp-hw: read-only preflight; no MMIO writes; hardware boot not performed");
}
