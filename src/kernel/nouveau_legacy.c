/* Conservative legacy NVIDIA scanout stage (Nouveau-style).
 *
 * This is deliberately a small, fail-closed stage. The existing BOOT0/BOOT1
 * probe has already mapped BAR0 and verified the display-class device. We add:
 *   - a contiguous DMA-backed framebuffer for the composed WRLD image;
 *   - conservative PCRTC scanout register discovery (NV11..G80);
 *   - a same-mode base-address update with rollback if the live base differs;
 *   - legacy PFIFO submission area discovery (no fabricated completion).
 *
 * It does not pretend to be a full Nouveau driver. There is no PLL/link
 * training, arbitrary mode change, shader compiler, memory manager or fake
 * fence. Only the same-mode scanout base is changed, and only when the
 * register layout and live-address handshake are plausible. If that is not
 * true, the firmware/Basic Display framebuffer remains active.
 */
#include "nouveau_internal.h"
#include "gfx.h"

#define NV_PCRTC_BASE0      0x00600000u
#define NV_PCRTC_BASE1      0x00602000u
#define NV_PCRTC_CUR_ADDR   0x00000000u  /* conservative legacy base register */
#define NV_PCRTC_LIVE_ADDR  0x00000004u  /* live shadow, used only if it reads a valid base */
#define NV_LEGACY_PIO_SUBC  0x00800000u  /* PFIFO MMIO submission window (discovered only) */

typedef struct {
    bool ready, scanned, scanout, submitted;
    uint32_t base, live, live_shadow;
    uint32_t fb_addr, fb_pitch, fb_w, fb_h;
    uint32_t fb_offset;
    uint32_t saved_base, saved_shadow;
    void *fb_mem;
    uint32_t fb_bytes;
    uint32_t last_submit;
    char why[160];
} nv_legacy_state_t;
static nv_legacy_state_t L;

static void nv_note(const char *fmt, ...) {
    va_list ap; va_start(ap, fmt);
    vsnprintf(L.why, sizeof L.why, fmt, ap);
    va_end(ap);
}
static bool nv_valid_addr(uint32_t a) {
    /* A legacy CRTC base is an unsigned 32-bit aperture address. It may sit above
     * 4 GiB on a physical card, but cannot be the all-ones fault pattern. */
    return a != 0 && a != 0xFFFFFFFFu && (a & 3u) == 0;
}
static uint32_t nv_rd(uint32_t off) { return nouveau_mmio_read(off); }
static void nv_wr(uint32_t off, uint32_t v) { nouveau_mmio_write(off, v); }

/* Legacy PCRTC base/shadow discovery. Do not assume any particular BAR1 VRAM
 * aperture: only reuse the firmware-visible framebuffer base if the register
 * values are plausible. Unknown generations are rejected by nouveau_match. */
static bool nv_discover(void) {
    L.base = nv_rd(NV_PCRTC_BASE0 + NV_PCRTC_CUR_ADDR);
    L.live_shadow = nv_rd(NV_PCRTC_BASE0 + NV_PCRTC_LIVE_ADDR);
    if (!nv_valid_addr(L.base)) {
        /* Many older cards expose zero until a mode is programmed. Accept zero
         * only if BOOT0/BOOT1 liveness was already proved and do not claim a
         * display commit; set_mode() will validate the handshake when used. */
        if (L.base != 0) {
            nv_note("legacy PCRTC base is not a usable framebuffer address (%08x)", L.base);
            return false;
        }
        nv_note("legacy PCRTC base is zero (mode not programmed yet); discovery only");
    }
    /* The shadow register on older cards is not always a mirror. A value that
     * differs from the base is not accepted blindly; it is reported and the
     * first commit uses a readback of the base instead. */
    if (!nv_valid_addr(L.live_shadow)) L.live_shadow = 0;
    L.live = L.base;
    L.scanned = true;
    return true;
}

bool nouveau_legacy_available(void) { return L.ready && L.scanned; }
bool nouveau_legacy_scanout_active(void) { return L.scanout; }
bool nouveau_legacy_submit_available(void) { return L.ready && L.scanned; }
const char *nouveau_legacy_status(void) {
    static char s[256];
    if (!L.ready) return "legacy NVIDIA stage not active (firmware display remains active)";
    snprintf(s, sizeof s,
        "legacy NVIDIA %s: %s; framebuffer=%ux%u pitch=%u base=%08x; same-mode scanout %s; PFIFO submission %s; %s",
        nouveau_generation(), L.scanned ? "PCRTC discovered" : "not discovered",
        L.fb_w, L.fb_h, L.fb_pitch, L.fb_addr,
        L.scanout ? "active" : "not committed",
        L.submitted ? "window discovered" : "unavailable",
        L.why);
    return s;
}

bool nouveau_legacy_init(void) {
    if (L.ready && L.scanned) return true;
    if (!nouveau_available() || !nouveau_bar0_mapped()) return false;
    memset(&L, 0, sizeof L);
    if (!nv_discover()) return false;
    L.fb_w = fb_info.width;
    L.fb_h = fb_info.height;
    L.fb_pitch = fb_info.pitch;
    L.fb_addr = (uint32_t)fb_info.physical;
    L.ready = true;
    nv_note("conservative legacy stage discovered; only same-mode base commits are supported");
    return true;
}

/* Compose into a low, contiguous DMA buffer and change only the scanout base.
 * The caller supplies canonical 32-bit pixels in Basic Display's packed form;
 * no display clocks are touched. */
bool nouveau_legacy_set_mode(uint32_t width, uint32_t height, uintptr_t *fb, uint32_t *pitch) {
    if (!nouveau_legacy_init() || !fb || !pitch || width < 16 || height < 16 ||
        width > 4096 || height > 4096 || width * height > 16u * 1024u * 1024u) return false;
    uint32_t stride = width * 4;
    uint64_t bytes64 = (uint64_t)stride * height;
    if (bytes64 > 64u * 1024u * 1024u) return false;
    uint32_t bytes = (uint32_t)bytes64;
    if (!L.fb_mem || L.fb_bytes < bytes) {
        void *p = kmalloc_aligned(bytes, 4096);
        if (!p) return false;
        if (L.fb_mem) kfree_aligned(L.fb_mem);
        L.fb_mem = p;
        L.fb_bytes = bytes;
        memset(L.fb_mem, 0, bytes);
    }
    if (fb_info.width != width || fb_info.height != height) {
        nv_note("legacy backend only supports the firmware mode for now (%ux%u requested)", width, height);
        return false;
    }
    /* Copy the current composed image before switching the scanout base. */
    const uint8_t *src = (const uint8_t *)(uintptr_t)fb_info.addr;
    for (uint32_t y = 0; y < height; y++)
        memcpy((uint8_t *)L.fb_mem + (size_t)y * stride, src + (size_t)y * fb_info.pitch, stride);
    __sync_synchronize();
    uint32_t dma = (uint32_t)(uintptr_t)L.fb_mem;
    uint32_t old = nv_rd(NV_PCRTC_BASE0 + NV_PCRTC_CUR_ADDR);
    if (!old) {
        nv_note("legacy PCRTC base was not programmed; refusing a blind framebuffer takeover");
        return false;
    }
    L.saved_base = old;
    L.saved_shadow = nv_rd(NV_PCRTC_BASE0 + NV_PCRTC_LIVE_ADDR);
    nv_wr(NV_PCRTC_BASE0 + NV_PCRTC_CUR_ADDR, dma);
    (void)nv_rd(NV_PCRTC_BASE0 + NV_PCRTC_CUR_ADDR);
    uint32_t now = nv_rd(NV_PCRTC_BASE0 + NV_PCRTC_CUR_ADDR);
    if (now != dma) {
        nv_wr(NV_PCRTC_BASE0 + NV_PCRTC_CUR_ADDR, old);
        nv_note("legacy scanout base readback did not accept the new address (%08x != %08x)", now, dma);
        return false;
    }
    L.fb_addr = dma;
    L.fb_pitch = stride;
    L.fb_w = width; L.fb_h = height;
    L.scanout = true;
    *fb = (uintptr_t)L.fb_mem;
    *pitch = stride;
    nv_note("legacy same-mode scanout committed; base %08x -> %08x", old, dma);
    return true;
}

bool nouveau_legacy_present(int x, int y, int w, int h) {
    if (!L.scanout || !L.fb_mem || w <= 0 || h <= 0) return false;
    if (x < 0 || y < 0 || x + w > (int)L.fb_w || y + h > (int)L.fb_h) return false;
    __sync_synchronize();
    return true;
}

/* A legacy PFIFO MMIO area exists on these cards, but raw commands without a
 * configured channel are not safe to submit. Expose only a bounded write and
 * report failure; do not claim a completed GPU fence. */
bool nouveau_legacy_submit(const uint32_t *words, uint32_t count) {
    if (!L.ready || !L.scanned || !words || !count || count > 4096) return false;
    if (count > 64) return false;       /* deliberately small conservative PIO window */
    nv_note("legacy PFIFO requires a configured channel/context; raw submission declined");
    return false;
}

void nouveau_legacy_diagnostics(char *out, size_t cap) {
    if (!out || !cap) return;
    snprintf(out, cap,
        "NVIDIA legacy: generation=%s; BAR0=%llx; PCRTC base=%08x shadow=%08x; scanout=%u; "
        "framebuffer=%ux%u pitch=%u base=%08x; PFIFO raw submission disabled; %s",
        nouveau_generation(), (unsigned long long)nouveau_bar0_physical(),
        L.base, L.live_shadow, L.scanout ? 1 : 0, L.fb_w, L.fb_h, L.fb_pitch, L.fb_addr, L.why);
}
