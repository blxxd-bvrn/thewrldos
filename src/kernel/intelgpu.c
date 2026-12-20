/* Intel Gen9 (Skylake through Comet Lake, plus Gen9 LP) bare-metal bring-up.
 *
 * Stage 1 is deliberately conservative: match a supported integrated GPU by
 * PCI vendor/device/class, map the 16 MiB GTTMMADR BAR, request and release
 * the render forcewake domain, and read the render command-streamer ring
 * registers while the GT is awake. No display register, GTT PTE, ring
 * register or batch buffer is written. The firmware framebuffer keeps the
 * screen live and gpu3d still uses its CPU fallback, so a missing or
 * unresponsive GPU cannot take the display or renderers down.
 *
 * Register references (Intel Gen9 PRM / Linux i915):
 *   BAR0 GTTMMADR: 16 MiB; MMIO 0..2 MiB, reserved, Global GTT at +8 MiB.
 *   FORCEWAKE_RENDER_GEN9     0x0A278, FORCEWAKE_ACK_RENDER_GEN9 0x00D84
 *   FORCEWAKE_KERNEL          bit 0
 *   RCS base 0x2000: RING_TAIL +0x30, RING_HEAD +0x34, RING_START +0x38,
 *   RING_CTL +0x3C, RING_MI_MODE +0x9C, RING_MODE_GEN7 +0x29C.
 */
#include "kernel.h"
#include "intelgpu.h"

#define INTEL_VENDOR               0x8086u
#define INTEL_DISPLAY_CLASS        0x03u
#define INTEL_BAR0_BYTES           (16u * 1024u * 1024u)   /* GTTMMADR */
#define INTEL_GTT_OFFSET           0x00800000u
#define INTEL_MMIO_LIMIT           INTEL_GTT_OFFSET        /* never touch the GTT half */

#define INTEL_FORCEWAKE_RENDER     0x0A278u
#define INTEL_FORCEWAKE_ACK_RENDER 0x00D84u
#define INTEL_FORCEWAKE_KERNEL     0x00000001u
#define INTEL_FW_TIMEOUT_MS        50u
#define INTEL_FW_MAX_POLLS         4000000u

#define INTEL_RCS_BASE             0x00002000u
#define INTEL_RCS_RING_TAIL        (INTEL_RCS_BASE + 0x30u)
#define INTEL_RCS_RING_HEAD        (INTEL_RCS_BASE + 0x34u)
#define INTEL_RCS_RING_START       (INTEL_RCS_BASE + 0x38u)
#define INTEL_RCS_RING_CTL         (INTEL_RCS_BASE + 0x3Cu)
#define INTEL_RCS_RING_MI_MODE     (INTEL_RCS_BASE + 0x9Cu)
#define INTEL_RCS_RING_MODE_GEN7   (INTEL_RCS_BASE + 0x29Cu)

typedef struct {
    uint16_t device;
    const char *family;
    const char *gt;
} intel_id_t;

/* Device IDs from the Linux i915 Gen9 tables. Kept explicit so an unknown
 * Intel ID always falls back instead of being poked with the wrong layout. */
static const intel_id_t intel_gen9_ids[] = {
    /* Skylake */
    { 0x1902, "Skylake", "GT1" }, { 0x1906, "Skylake", "GT1" }, { 0x190A, "Skylake", "GT1" },
    { 0x190B, "Skylake", "GT1" }, { 0x190E, "Skylake", "GT1" }, { 0x1913, "Skylake", "GT1" },
    { 0x1915, "Skylake", "GT1" }, { 0x1917, "Skylake", "GT1" },
    { 0x1912, "Skylake", "GT2" }, { 0x1916, "Skylake", "GT2" }, { 0x191A, "Skylake", "GT2" },
    { 0x191B, "Skylake", "GT2" }, { 0x191D, "Skylake", "GT2" }, { 0x191E, "Skylake", "GT2" },
    { 0x1921, "Skylake", "GT2" },
    { 0x1923, "Skylake", "GT3" }, { 0x1926, "Skylake", "GT3" }, { 0x1927, "Skylake", "GT3" },
    { 0x192A, "Skylake", "GT3" }, { 0x192B, "Skylake", "GT3" }, { 0x192D, "Skylake", "GT3" },
    { 0x1932, "Skylake", "GT4" }, { 0x193A, "Skylake", "GT4" }, { 0x193B, "Skylake", "GT4" },
    { 0x193D, "Skylake", "GT4" },
    /* Apollo Lake / Gemini Lake (Gen9 LP) */
    { 0x0A84, "Apollo Lake", "GT1" }, { 0x1A84, "Apollo Lake", "GT1" }, { 0x1A85, "Apollo Lake", "GT1.5" },
    { 0x5A84, "Apollo Lake", "GT1.5" }, { 0x5A85, "Apollo Lake", "GT1" },
    { 0x3184, "Gemini Lake", "GT1.5" }, { 0x3185, "Gemini Lake", "GT1" },
    /* Kaby Lake and Amber Lake */
    { 0x5902, "Kaby Lake", "GT1" }, { 0x5906, "Kaby Lake", "GT1" }, { 0x5908, "Kaby Lake", "GT1" },
    { 0x590A, "Kaby Lake", "GT1" }, { 0x590B, "Kaby Lake", "GT1" }, { 0x590E, "Kaby Lake", "GT1" },
    { 0x5913, "Kaby Lake", "GT1" }, { 0x5915, "Kaby Lake", "GT1" },
    { 0x5912, "Kaby Lake", "GT2" }, { 0x5916, "Kaby Lake", "GT2" }, { 0x5917, "Kaby Lake", "GT2" },
    { 0x591A, "Kaby Lake", "GT2" }, { 0x591B, "Kaby Lake", "GT2" }, { 0x591C, "Kaby Lake", "GT2" },
    { 0x591D, "Kaby Lake", "GT2" }, { 0x591E, "Kaby Lake", "GT2" }, { 0x5921, "Kaby Lake", "GT2" },
    { 0x87C0, "Kaby Lake", "GT2" },
    { 0x5923, "Kaby Lake", "GT3" }, { 0x5926, "Kaby Lake", "GT3" }, { 0x5927, "Kaby Lake", "GT3" },
    { 0x593B, "Kaby Lake", "GT4" },
    /* Coffee Lake and Whiskey Lake */
    { 0x3E90, "Coffee Lake", "GT1" }, { 0x3E93, "Coffee Lake", "GT1" }, { 0x3E99, "Coffee Lake", "GT1" },
    { 0x3E9C, "Coffee Lake", "GT1" },
    { 0x3E91, "Coffee Lake", "GT2" }, { 0x3E92, "Coffee Lake", "GT2" }, { 0x3E94, "Coffee Lake", "GT2" },
    { 0x3E96, "Coffee Lake", "GT2" }, { 0x3E98, "Coffee Lake", "GT2" }, { 0x3E9A, "Coffee Lake", "GT2" },
    { 0x3E9B, "Coffee Lake", "GT2" }, { 0x3EA9, "Coffee Lake", "GT2" },
    { 0x3EA5, "Coffee Lake", "GT3" }, { 0x3EA6, "Coffee Lake", "GT3" }, { 0x3EA7, "Coffee Lake", "GT3" },
    { 0x3EA8, "Coffee Lake", "GT3" },
    { 0x3EA1, "Whiskey Lake", "GT1" }, { 0x3EA4, "Whiskey Lake", "GT1" },
    { 0x3EA0, "Whiskey Lake", "GT2" }, { 0x3EA3, "Whiskey Lake", "GT2" },
    { 0x3EA2, "Whiskey Lake", "GT3" },
    { 0x87CA, "Amber Lake", "GT2" },
    /* Comet Lake */
    { 0x9BA2, "Comet Lake", "GT1" }, { 0x9BA4, "Comet Lake", "GT1" }, { 0x9BA5, "Comet Lake", "GT1" },
    { 0x9BA8, "Comet Lake", "GT1" }, { 0x9B21, "Comet Lake", "GT1" }, { 0x9BAA, "Comet Lake", "GT1" },
    { 0x9BAC, "Comet Lake", "GT1" },
    { 0x9BC2, "Comet Lake", "GT2" }, { 0x9BC4, "Comet Lake", "GT2" }, { 0x9BC5, "Comet Lake", "GT2" },
    { 0x9BC6, "Comet Lake", "GT2" }, { 0x9BC8, "Comet Lake", "GT2" }, { 0x9BE6, "Comet Lake", "GT2" },
    { 0x9BF6, "Comet Lake", "GT2" }, { 0x9B41, "Comet Lake", "GT2" }, { 0x9BCA, "Comet Lake", "GT2" },
    { 0x9BCC, "Comet Lake", "GT2" },
};

static const intel_id_t *lookup(uint16_t device) {
    for (size_t i = 0; i < ARRAY_LEN(intel_gen9_ids); i++)
        if (intel_gen9_ids[i].device == device) return &intel_gen9_ids[i];
    return NULL;
}

#ifdef INTELGPU_HOST_TEST
uint32_t intelgpu_test_mmio_read(uint32_t offset);
void intelgpu_test_mmio_write(uint32_t offset, uint32_t value);
static uint32_t mmio_read(uint32_t off) { return intelgpu_test_mmio_read(off); }
static void mmio_write(uint32_t off, uint32_t value) { intelgpu_test_mmio_write(off, value); }
#else
static uintptr_t mmio_base;
static uint32_t mmio_read(uint32_t off) {
    return off < INTEL_MMIO_LIMIT ? *(volatile uint32_t *)(mmio_base + off) : 0xFFFFFFFFu;
}
static void mmio_write(uint32_t off, uint32_t value) {
    if (off < INTEL_MMIO_LIMIT) *(volatile uint32_t *)(mmio_base + off) = value;
}
#endif

static uintptr_t mapped_base;
static uint64_t bar0_physical;
static const intel_id_t *detected;
static bool ready;
static char status[192] = "not probed";
static uint32_t reg_fw_ack_get, reg_fw_ack_put;
static uint32_t fw_get_polls, fw_put_polls, fw_get_ms, fw_put_ms;
static uint32_t reg_ring_ctl, reg_ring_start, reg_ring_head, reg_ring_tail, reg_mode, reg_mi_mode;

static void set_status(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(status, sizeof status, fmt, ap);
    va_end(ap);
}

const char *intelgpu_name(void) {
    static char name[48];
    if (!detected) return "Intel Gen9 GPU";
    snprintf(name, sizeof name, "Intel %s %s", detected->family, detected->gt);
    return name;
}

bool intelgpu_match(const pci_dev_t *p) {
    return p && p->vendor == INTEL_VENDOR && p->cls == INTEL_DISPLAY_CLASS && lookup(p->device) != NULL;
}

bool intelgpu_available(void) { return ready; }
const char *intelgpu_status(void) { return status; }

/* Poll one forcewake ack bit, bounded by both the kernel tick clock and a
 * hard iteration limit in case the timer is not running yet. A read of all
 * ones means the BAR is dead (unassigned or behind an unavailable function),
 * not a slow power well, so stop immediately. */
static bool fw_wait(uint32_t ack_off, bool want_set, uint32_t start, uint32_t *polls, uint32_t *last_ack) {
    for (;;) {
        uint32_t ack = mmio_read(ack_off);
        (*polls)++;
        if (last_ack) *last_ack = ack;
        if (ack == 0xFFFFFFFFu) return false;
        if (((ack & INTEL_FORCEWAKE_KERNEL) != 0) == want_set) return true;
        if ((uint32_t)(timer_ticks() - start) >= INTEL_FW_TIMEOUT_MS || *polls >= INTEL_FW_MAX_POLLS) return false;
        __asm__ volatile("pause" ::: "memory");
    }
}

bool intelgpu_probe(const pci_dev_t *p) {
#ifndef INTELGPU_HOST_TEST
    mmio_base = 0;
#endif
    mapped_base = 0; bar0_physical = 0; detected = NULL; ready = false;
    status[0] = 0;
    reg_fw_ack_get = reg_fw_ack_put = 0;
    fw_get_polls = fw_put_polls = fw_get_ms = fw_put_ms = 0;
    reg_ring_ctl = reg_ring_start = reg_ring_head = reg_ring_tail = reg_mode = reg_mi_mode = 0;

    if (!p) { set_status("no PCI device"); return false; }
    if (p->vendor != INTEL_VENDOR) { set_status("not an Intel PCI device"); return false; }
    if (p->cls != INTEL_DISPLAY_CLASS) {
        set_status("Intel 8086:%04x is not a display adapter", p->device);
        return false;
    }
    detected = lookup(p->device);
    if (!detected) {
        set_status("Intel 8086:%04x is not a supported Gen9 integrated GPU", p->device);
        return false;
    }

    bool is_io = true;
    uint64_t bar = pci_bar64(p, 0, &is_io);
    if (is_io || !bar || bar + INTEL_BAR0_BYTES < bar) {
        set_status("%s: GTTMMADR BAR0 is missing or not a memory BAR", intelgpu_name());
        return false;
    }
    bar0_physical = bar;

    pci_enable(p, false, true);              /* memory space decode; no interrupts */
    uintptr_t mapped = paging_map_mmio(bar, INTEL_BAR0_BYTES);
    if (!mapped) {
        set_status("%s: cannot map GTTMMADR at %llx", intelgpu_name(), (unsigned long long)bar);
        return false;
    }
    mapped_base = mapped;

    /* Render forcewake domain: wait out a stale kernel ack, request, confirm. */
    uint32_t polls = 0, ack = 0, start = timer_ticks();
    if (!fw_wait(INTEL_FORCEWAKE_ACK_RENDER, false, start, &polls, &ack)) {
        if (ack == 0xFFFFFFFFu) set_status("%s: MMIO did not respond (read 0xFFFFFFFF)", intelgpu_name());
        else set_status("%s: render forcewake ack did not clear (ack=%08x)", intelgpu_name(), ack);
        return false;
    }
    start = timer_ticks();
    mmio_write(INTEL_FORCEWAKE_RENDER, INTEL_FORCEWAKE_KERNEL);
    if (!fw_wait(INTEL_FORCEWAKE_ACK_RENDER, true, start, &polls, &ack)) {
        mmio_write(INTEL_FORCEWAKE_RENDER, 0);   /* only our own request was written */
        if (ack == 0xFFFFFFFFu) set_status("%s: MMIO did not respond after forcewake request", intelgpu_name());
        else set_status("%s: render forcewake timed out (ack=%08x)", intelgpu_name(), ack);
        return false;
    }
    fw_get_polls = polls;
    fw_get_ms = (uint32_t)(timer_ticks() - start);
    reg_fw_ack_get = ack;

    /* Read-only diagnostics while the GT is awake: no ring or GTT writes. */
    reg_ring_tail = mmio_read(INTEL_RCS_RING_TAIL);
    reg_ring_head = mmio_read(INTEL_RCS_RING_HEAD);
    reg_ring_start = mmio_read(INTEL_RCS_RING_START);
    reg_ring_ctl = mmio_read(INTEL_RCS_RING_CTL);
    reg_mi_mode = mmio_read(INTEL_RCS_RING_MI_MODE);
    reg_mode = mmio_read(INTEL_RCS_RING_MODE_GEN7);

    start = timer_ticks();
    polls = 0;
    mmio_write(INTEL_FORCEWAKE_RENDER, 0);
    bool put_ok = fw_wait(INTEL_FORCEWAKE_ACK_RENDER, false, start, &polls, &ack);
    fw_put_polls = polls;
    fw_put_ms = (uint32_t)(timer_ticks() - start);
    reg_fw_ack_put = ack;
    if (!put_ok) {
        if (ack == 0xFFFFFFFFu) set_status("%s: MMIO did not respond releasing forcewake", intelgpu_name());
        else set_status("%s: render forcewake ack did not clear after release (ack=%08x)", intelgpu_name(), ack);
        return false;
    }

    ready = true;
    set_status("%s mapped; render forcewake OK; firmware scanout and CPU rendering remain active", intelgpu_name());
    klog("intelgpu: 8086:%04x %s: BAR0 %llx mapped, render forcewake ack=%08x (%u ms, %u polls; release %u ms, %u polls), RCS ring ctl=%08x start=%08x head=%08x tail=%08x",
         p->device, intelgpu_name(), (unsigned long long)bar, reg_fw_ack_get, fw_get_ms, fw_get_polls, fw_put_ms, fw_put_polls,
         reg_ring_ctl, reg_ring_start, reg_ring_head, reg_ring_tail);
    klog("intelgpu: bring-up stage only: display engine, GTT entries, rings and 3D state are untouched; CPU 3D fallback active");
    return true;
}

void intelgpu_diagnostics(char *out, size_t cap) {
    if (!out || !cap) return;
    if (!detected) { snprintf(out, cap, "Intel GPU: %s\n", status); return; }
    snprintf(out, cap,
        "Intel GPU: 8086:%04x %s (Gen9), BAR0 %llx (%s)\n"
        "Intel bring-up: render forcewake ack=%08x read %u ms/%u polls, release %u ms/%u polls\n"
        "Intel RCS ring (read-only): ctl=%08x start=%08x head=%08x tail=%08x mi_mode=%08x mode=%08x\n"
        "Intel status: %s\n",
        detected->device, intelgpu_name(), (unsigned long long)bar0_physical, mapped_base ? "GTTMMADR mapped" : "unmapped",
        reg_fw_ack_get, fw_get_ms, fw_get_polls, fw_put_ms, fw_put_polls,
        reg_ring_ctl, reg_ring_start, reg_ring_head, reg_ring_tail, reg_mi_mode, reg_mode, status);
}

const driver_t drv_intelgpu = {
    "intelgpu",
    "Intel Gen9 integrated graphics (bring-up: MMIO and forcewake, CPU rendering)",
    DC_DISPLAY, "PCI", intelgpu_match
};
DRIVER_REGISTER(drv_intelgpu);
