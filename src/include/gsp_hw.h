/* Read-only GSP hardware preflight for Turing/Ampere/Ada.
 *
 * This module never writes MMIO. It reads the BOOT0/BOOT1, Falcon and FB/VGA
 * registers, checks the prepared WPR/FRTS layout and reports which hardware
 * boot hooks are still missing before gsp_boot() can run on real silicon. */
#ifndef GSP_HW_H
#define GSP_HW_H
#include "gsp.h"

#define GSP_HW_REG_BOOT0 0x000000u
#define GSP_HW_REG_BOOT1 0x000004u

typedef struct {
    uint16_t device;
    char chip[16];
    char family[16];
    uint32_t boot0, boot1;
    uint32_t fb_reg;
    uint32_t vga_workspace_reg;
    uint32_t falcon_app_ver;
    uint32_t falcon_doorbell;
    uint64_t fb_size;
    uint64_t vga_workspace;
    bool boot_live;
    bool fb_size_valid;
    bool vga_workspace_valid;
    bool firmware_loaded;
    bool layout_valid;
    bool need_frts;
    bool frts_in_range;
    bool wpr_in_range;
    bool fwsec_frts_ready;
    bool falcon_reset_ready;
    bool sec2_booter_ready;
    bool rm_init_ready;
} gsp_hw_preflight_t;

/* Read-only hardware/layout preflight. Returns GSP_OK when the board and
 * burst/register reads succeeded; stage readiness is reported in `out`. */
gsp_err_t gsp_hw_preflight(gsp_state_t *g, gsp_hw_preflight_t *out, char *report, size_t cap);

/* Run gsp_hw_preflight() and emit bounded `gsp-hw:` log lines through g->ops.log. */
void gsp_hw_log_preflight(gsp_state_t *g);

/* First missing boot stage, or "none (all hooks present; hardware still required)". */
const char *gsp_hw_next_stage(const gsp_hw_preflight_t *p);
#endif
