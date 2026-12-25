/* NVIDIA Pascal (GP10x) PFIFO/GPFIFO channel foundation.
 *
 * Opt-in, fail-closed channel bring-up for Pascal GP104/GP106/GP107 using the
 * same GP100 FIFO/RAMFC/runlist layout as Nouveau (gk104/gp100 FIFO):
 *   - channel user page, 4 KiB RAMFC/instance page, runlist page, 8 KiB GPFIFO
 *     and a bounded driver push buffer are allocated in VRAM;
 *   - RAMFC fields and the GP100 49-bit VMM join are populated from Nouveau's
 *     gk104_fifo_gpfifo_new_ and gp100_vmm_join;
 *   - PFIFO/PBDMA, runlist 0 (channel group + channel) and channel scheduling
 *     registers are programmed;
 *   - completion is only accepted when the GPU/PBDMA advances the channel's
 *     GPFIFO GET pointer to the submitted PUT pointer.  Timeouts mark the
 *     channel wedged and pin all resident VRAM objects; no fence is invented.
 *
 * The self-test submits an empty (zero-length) GPFIFO entry and waits for GET
 * to advance.  This checks channel scheduling without binding an engine class.
 * Physical hardware validation remains outstanding; QEMU has no emulated
 * NVIDIA GPU that this path can drive. */
#include "kernel.h"
#include "nouveau_internal.h"

#define NV_PFIFO_PBDMA_NUMBER       0x002004u
#define NV_PFIFO_PBDMA_ENABLE       0x000204u
#define NV_PFIFO_PBDMA_MAP_BASE     0x002390u
#define NV_PFIFO_USER_BASE          0x002254u
#define NV_PFIFO_INTR               0x002100u
#define NV_PFIFO_INTR_EN            0x002140u
#define NV_PFIFO_RUNLIST_SUBMIT     0x002270u
#define NV_PFIFO_RUNLIST_COUNT      0x002274u
#define NV_PFIFO_RUNLIST_STATUS     0x002284u
#define NV_PFIFO_RUNLIST_ACK        0x002a00u
#define NV_PFIFO_CHAN_KICK          0x002634u
#define NV_PFIFO_CHAN_CTRL          0x00800000u
#define NV_PFIFO_CHAN_CTRL_STATUS   0x00800004u
#define NV_PFIFO_PBDMA_BASE         0x040000u
#define NV_PFIFO_PBDMA_STRIDE       0x00002000u

#define NV_FIFO_GPFIFO_ENTRIES      1024u
#define NV_FIFO_GPFIFO_BYTES        (NV_FIFO_GPFIFO_ENTRIES * 8u)
#define NV_FIFO_PUSHBUF_BYTES       0x1000u
#define NV_FIFO_TIMEOUT_MS_DEFAULT  2000u
#define NV_FIFO_MAX_PUSHBUF_DWORDS  (NV_FIFO_PUSHBUF_BYTES / 4u)

#define NV_RAMFC_USER_LO            0x008u
#define NV_RAMFC_USER_HI            0x00cu
#define NV_RAMFC_INSTANCE           0x010u
#define NV_RAMFC_030                0x030u
#define NV_RAMFC_GPFIFO_LO          0x048u
#define NV_RAMFC_GPFIFO_HI          0x04cu
#define NV_RAMFC_084                0x084u
#define NV_RAMFC_094                0x094u
#define NV_RAMFC_09C                0x09cu
#define NV_RAMFC_0AC                0x0acu
#define NV_RAMFC_0B8                0x0b8u
#define NV_RAMFC_0E4                0x0e4u
#define NV_RAMFC_CHID               0x0e8u
#define NV_RAMFC_0F8                0x0f8u
#define NV_RAMFC_0FC                0x0fcu
#define NV_RAMFC_VMM_BASE           0x200u
#define NV_RAMFC_VMM_LIMIT          0x208u

typedef struct {
    bool ready, wedged, pinned, hw_started, selftest_passed;
    nouveau_vram_obj_t user, inst, runlist, gpfifo, pushbuf;
    uint32_t chid, pbdma_nr, ilength_log2;
    uint32_t put_index;
    uint32_t completed, failed_submits;
    uint32_t last_get;
    uint64_t last_completed;
    char status[256];
} nv_cmd_t;

static nv_cmd_t C = { .status = "NVIDIA PFIFO: not probed" };

static void cmd_set_status(const char *fmt, ...) {
    va_list ap; va_start(ap, fmt);
    vsnprintf(C.status, sizeof C.status, fmt, ap);
    va_end(ap);
}
static bool cmd_fail(const char *fmt, ...) {
    va_list ap; va_start(ap, fmt);
    vsnprintf(C.status, sizeof C.status, fmt, ap);
    va_end(ap);
    return false;
}
static uint32_t cmd_rd(uint32_t off) { return nouveau_mmio_read(off); }
static void cmd_wr(uint32_t off, uint32_t v) { nouveau_mmio_write(off, v); }
static void cmd_mask(uint32_t reg, uint32_t mask, uint32_t val) {
    uint32_t old = cmd_rd(reg);
    cmd_wr(reg, (old & ~mask) | (val & mask));
}
static bool cmd_wait_clear(uint32_t reg, uint32_t mask, uint32_t timeout_ms) {
    uint32_t start = timer_ticks();
    for (uint32_t i = 0; i < 200000u; i++) {
        if ((cmd_rd(reg) & mask) == 0) return true;
        if ((uint32_t)(timer_ticks() - start) >= timeout_ms) break;
    }
    return false;
}

static bool vram_zero_obj(const nouveau_vram_obj_t *obj) {
    static const uint8_t zeros[256] = { 0 };
    if (!obj || !obj->live) return false;
    for (uint32_t off = 0; off < obj->bytes; off += sizeof zeros) {
        uint32_t n = obj->bytes - off < sizeof zeros ? obj->bytes - off : (uint32_t)sizeof zeros;
        if (!nouveau_vram_write(obj, off, zeros, n)) return false;
    }
    return true;
}
static bool cmd_write_u32(const nouveau_vram_obj_t *obj, uint32_t off, uint32_t v) {
    return nouveau_vram_write(obj, off, &v, 4u);
}
static bool cmd_write_u64(const nouveau_vram_obj_t *obj, uint32_t off, uint64_t v) {
    uint32_t w[2] = { (uint32_t)v, (uint32_t)(v >> 32) };
    return nouveau_vram_write(obj, off, w, 8u);
}
static bool cmd_read_u32(const nouveau_vram_obj_t *obj, uint32_t off, uint32_t *v) {
    return nouveau_vram_read(obj, off, v, 4u);
}
static bool cmd_user_get(uint32_t *out) {
    return cmd_read_u32(&C.user, 0x88u, out);
}

static bool cmd_alloc(nouveau_vram_obj_t *obj, uint32_t bytes) {
    if (!nouveau_vram_alloc(obj, bytes, NOUVEAU_VRAM_PAGE)) return false;
    if (!vram_zero_obj(obj)) { nouveau_vram_free(obj); return false; }
    return true;
}
static void cmd_free_all(void) {
    if (C.pushbuf.live) nouveau_vram_free(&C.pushbuf);
    if (C.gpfifo.live) nouveau_vram_free(&C.gpfifo);
    if (C.runlist.live) nouveau_vram_free(&C.runlist);
    if (C.inst.live) nouveau_vram_free(&C.inst);
    if (C.user.live) nouveau_vram_free(&C.user);
    memset(&C.user, 0, sizeof C.user);
    memset(&C.inst, 0, sizeof C.inst);
    memset(&C.runlist, 0, sizeof C.runlist);
    memset(&C.gpfifo, 0, sizeof C.gpfifo);
    memset(&C.pushbuf, 0, sizeof C.pushbuf);
}

bool nouveau_cmd_ready(void) { return C.ready && !C.wedged && C.selftest_passed; }
bool nouveau_cmd_wedged(void) { return C.wedged; }
uint64_t nouveau_cmd_last_completed(void) { return C.last_completed; }
const char *nouveau_cmd_status(void) { return C.status; }

void nouveau_cmd_reset(void) {
    cmd_free_all();
    memset(&C, 0, sizeof C);
    snprintf(C.status, sizeof C.status, "NVIDIA PFIFO: not probed");
}

static bool order_base_2_exact(uint32_t v, uint32_t *out) {
    if (!v || (v & (v - 1u)) || !out) return false;
    uint32_t n = 0;
    while ((1u << n) < v) n++;
    *out = n;
    return true;
}

static bool cmd_init_objects(void) {
    if (!cmd_alloc(&C.user, 0x1000u) || !cmd_alloc(&C.inst, 0x1000u) ||
        !cmd_alloc(&C.runlist, 0x1000u) || !cmd_alloc(&C.gpfifo, NV_FIFO_GPFIFO_BYTES) ||
        !cmd_alloc(&C.pushbuf, NV_FIFO_PUSHBUF_BYTES))
        return false;
    C.chid = 0;
    if (!order_base_2_exact(NV_FIFO_GPFIFO_ENTRIES, &C.ilength_log2)) return false;
    uint64_t gpfifo_va = C.gpfifo.offset;
    /* RAMFC layout copied from Nouveau gk104_fifo_gpfifo_new_ (GP100 uses the
     * same fields; GP100 adds the VMM join at 0x200/0x208). */
    bool ok = cmd_write_u64(&C.inst, NV_RAMFC_USER_LO, C.user.offset) &&
              cmd_write_u32(&C.inst, NV_RAMFC_INSTANCE, 0x0000faceu) &&
              cmd_write_u32(&C.inst, NV_RAMFC_030, 0xfffff902u) &&
              cmd_write_u64(&C.inst, NV_RAMFC_GPFIFO_LO, gpfifo_va) &&
              cmd_write_u32(&C.inst, NV_RAMFC_GPFIFO_HI,
                            (uint32_t)((gpfifo_va >> 32) & 0xffffffffu) |
                            (C.ilength_log2 << 16)) &&
              cmd_write_u32(&C.inst, NV_RAMFC_084, 0x20400000u) &&
              cmd_write_u32(&C.inst, NV_RAMFC_094, 0x30000001u) &&
              cmd_write_u32(&C.inst, NV_RAMFC_09C, 0x00000100u) &&
              cmd_write_u32(&C.inst, NV_RAMFC_0AC, 0x0000001fu) &&
              cmd_write_u32(&C.inst, NV_RAMFC_0B8, 0xf8000000u) &&
              cmd_write_u32(&C.inst, NV_RAMFC_0E4, 0u) &&
              cmd_write_u32(&C.inst, NV_RAMFC_CHID, C.chid) &&
              cmd_write_u32(&C.inst, NV_RAMFC_0F8, 0x10003080u) &&
              cmd_write_u32(&C.inst, NV_RAMFC_0FC, 0x10000010u);
    /* GP100 VMM join: VER2 | 64 KiB page mode | page-directory base; limit-1. */
    uint64_t join_base = (1ull << 10) | (1ull << 11) | nouveau_vm_root_addr();
    uint64_t join_limit = (1ull << 49) - 1ull;
    ok = ok && cmd_write_u64(&C.inst, NV_RAMFC_VMM_BASE, join_base) &&
         cmd_write_u64(&C.inst, NV_RAMFC_VMM_LIMIT, join_limit);
    /* Runlist 0 entry: channel group (gp100 cgrp_force) then channel. */
    uint32_t cgrp = (1u << 26) | (128u << 18) | (3u << 14) | 0x00002000u | C.chid;
    uint32_t chan_lo = C.chid;
    uint32_t chan_hi = (uint32_t)(C.inst.offset >> 12);
    ok = ok && cmd_write_u32(&C.runlist, 0, cgrp) &&
         cmd_write_u32(&C.runlist, 4, 0u) &&
         cmd_write_u32(&C.runlist, 8, chan_lo) &&
         cmd_write_u32(&C.runlist, 12, chan_hi);
    if (!ok) return false;
    nouveau_vram_flush();
    return true;
}

static bool cmd_program_fifo(void) {
    uint32_t nr = cmd_rd(NV_PFIFO_PBDMA_NUMBER) & 0xffu;
    if (!nr || nr > 16u)
        return cmd_fail("NVIDIA PFIFO: invalid PBDMA count %u", nr);
    bool runlist0_mapped = false;
    for (uint32_t i = 0; i < nr; i++) {
        uint32_t map = cmd_rd(NV_PFIFO_PBDMA_MAP_BASE + i * 4u);
        if (map == 0xFFFFFFFFu)
            return cmd_fail("NVIDIA PFIFO: PBDMA map unreadable");
        if (map & 1u) runlist0_mapped = true;
    }
    if (!runlist0_mapped)
        return cmd_fail("NVIDIA PFIFO: no PBDMA maps runlist 0");
    C.pbdma_nr = nr;
    cmd_wr(NV_PFIFO_PBDMA_ENABLE, (1u << nr) - 1u);
    for (uint32_t i = 0; i < nr; i++) {
        uint32_t base = NV_PFIFO_PBDMA_BASE + i * NV_PFIFO_PBDMA_STRIDE;
        cmd_mask(base + 0x13cu, 0x10000100u, 0u);
        cmd_wr(base + 0x108u, 0xffffffffu);
        cmd_wr(base + 0x10cu, 0xfffffeffu);
        cmd_wr(base + 0x148u, 0xffffffffu);
        cmd_wr(base + 0x14cu, 0xffffffffu);
        cmd_wr(base + 0x12cu, 0x0000ffffu);
    }
    /* 0x2254 carries the BAR1-VMM address of the channel user-register
     * aperture; our BAR1 VMM identity-maps VRAM, so it is user->offset. */
    cmd_wr(NV_PFIFO_USER_BASE, 0x10000000u | ((C.user.offset >> 12) & 0xfffffu));
    cmd_wr(NV_PFIFO_INTR, 0xffffffffu);
    cmd_wr(NV_PFIFO_INTR_EN, 0x7fffffffu);

    uint32_t ch = NV_PFIFO_CHAN_CTRL + C.chid * 8u;
    uint32_t st = NV_PFIFO_CHAN_CTRL_STATUS + C.chid * 8u;
    cmd_mask(st, 0x000f0000u, 0u);
    cmd_wr(ch, 0x80000000u | (C.inst.offset >> 12));
    cmd_mask(st, 0x00000400u, 0x00000400u);
    cmd_wr(NV_PFIFO_RUNLIST_SUBMIT, (C.runlist.offset >> 12) & 0xffffffffu);
    cmd_wr(NV_PFIFO_RUNLIST_COUNT, 2u); /* runlist 0, two entries */
    if (!cmd_wait_clear(NV_PFIFO_RUNLIST_STATUS, 0x00100000u, 2000u))
        return cmd_fail("NVIDIA PFIFO: runlist 0 update timed out");
    cmd_wr(NV_PFIFO_RUNLIST_ACK, 1u);
    cmd_mask(st, 0x00000400u, 0x00000400u);
    cmd_wr(NV_PFIFO_CHAN_KICK, 0x01000000u | C.chid);
    if (!cmd_wait_clear(NV_PFIFO_CHAN_KICK, 0x00100000u, 2000u))
        return cmd_fail("NVIDIA PFIFO: channel kick timed out");
    return true;
}

static void cmd_pin(const char *why) {
    C.pinned = true;
    C.wedged = true;
    cmd_set_status("NVIDIA PFIFO wedged: %s; resident VRAM objects pinned (%u); CPU/firmware fallback retained",
                   why, (C.user.live ? 1u : 0u) + (C.inst.live ? 1u : 0u) +
                   (C.runlist.live ? 1u : 0u) + (C.gpfifo.live ? 1u : 0u) +
                   (C.pushbuf.live ? 1u : 0u));
}

/* Submit one GPFIFO entry.  nwords==0 submits an empty entry (used by the
 * channel scheduling self-test).  Completion is observed only through the
 * PBDMA-written GET pointer. */
static bool cmd_submit_once(const uint32_t *words, uint32_t nwords, bool count,
                            uint32_t timeout_ms, uint64_t *fence_out) {
    if (fence_out) *fence_out = 0;
    if (!C.ready || C.wedged) return cmd_fail("NVIDIA PFIFO: channel not ready/wedged");
    if (!timeout_ms) timeout_ms = NV_FIFO_TIMEOUT_MS_DEFAULT;
    if (timeout_ms > 10000u) timeout_ms = 10000u;
    if (nwords > NV_FIFO_MAX_PUSHBUF_DWORDS)
        return cmd_fail("NVIDIA PFIFO: push buffer exceeds %u dwords", NV_FIFO_MAX_PUSHBUF_DWORDS);
    if (nwords && (!words || !nouveau_vram_write(&C.pushbuf, 0, words, nwords * 4u)))
        return cmd_fail("NVIDIA PFIFO: push buffer staging failed");
    uint32_t get = 0;
    if (!cmd_user_get(&get))
        return cmd_fail("NVIDIA PFIFO: cannot read GPFIFO GET register");
    C.last_get = get;
    if (get != C.put_index) {
        cmd_pin("channel GET pointer was not idle");
        return false;
    }
    uint32_t length = nwords * 4u;
    uint64_t push_va = C.pushbuf.offset;
    uint32_t entry[2] = {
        (uint32_t)(push_va & 0xffffffffu),
        (uint32_t)((push_va >> 32) & 0xffu) | (length << 8)
    };
    uint32_t slot = C.put_index;
    if (!nouveau_vram_write(&C.gpfifo, slot * 8u, entry, 8u)) {
        cmd_pin("GPFIFO entry write failed");
        return false;
    }
    nouveau_vram_flush();
    uint32_t next = (slot + 1u) & (NV_FIFO_GPFIFO_ENTRIES - 1u);
    if (!cmd_write_u32(&C.user, 0x8cu, next)) {
        cmd_pin("channel PUT write failed");
        return false;
    }
    C.put_index = next;
    nouveau_vram_flush();
    __sync_synchronize();
    uint32_t start = timer_ticks();
    bool done = false;
    for (uint32_t i = 0; i < 200000u; i++) {
        if (cmd_user_get(&get) && get == next) { done = true; break; }
        if ((uint32_t)(timer_ticks() - start) >= timeout_ms) break;
    }
    C.last_get = get;
    if (!done) {
        C.failed_submits++;
        cmd_pin("GPFIFO completion timed out (GET did not reach PUT)");
        return false;
    }
    if (count) {
        C.completed++;
        C.last_completed = C.completed;
        if (fence_out) *fence_out = C.last_completed;
        cmd_set_status("NVIDIA PFIFO submit OK: ch=%u put=%u get=%u completed=%u (GPFIFO GET completion)",
                       C.chid, next, get, C.completed);
    }
    return true;
}

bool nouveau_cmd_submit(const uint32_t *words, uint32_t nwords,
                        uint32_t timeout_ms, uint64_t *fence) {
    if (fence) *fence = 0;
    if (!words || !nwords) return false;
    if (!nouveau_cmd_ready()) return false;
    return cmd_submit_once(words, nwords, true, timeout_ms, fence);
}

bool nouveau_cmd_probe(void) {
    if (nouveau_cmd_ready()) return true;
    if (C.wedged) return false;
    nouveau_cmd_reset();
    if (!nouveau_vm_ready())
        return cmd_fail("NVIDIA PFIFO unavailable: VMM/BAR1 stage not ready");
    if (!cmd_init_objects()) {
        cmd_free_all();
        return cmd_fail("NVIDIA PFIFO: VRAM object/page-table setup failed");
    }
    /* From here on the GPU may reference VRAM; failures pin rather than free. */
    C.hw_started = true;
    C.ready = true;                     /* allow cmd_submit_once during self-test */
    if (!cmd_program_fifo()) {
        /* PFIFO/channel registers may already have been touched; keep the
         * resident VRAM objects pinned until a reboot rather than freeing
         * memory the GPU could still reference. */
        C.ready = false;
        C.pinned = true;
        C.wedged = true;
        return false;
    }
    if (!cmd_submit_once(NULL, 0, false, 2000u, NULL)) {
        C.ready = false;
        return false;
    }
    C.ready = true;
    C.selftest_passed = true;
    cmd_set_status("NVIDIA PFIFO ready: Pascal GP10x channel ch=%u pbdma=%u "
                   "gpfifo=%llx user=%llx runlist=%llx; empty-GPFIFO self-test passed; "
                   "physical validation pending",
                   C.chid, C.pbdma_nr, (unsigned long long)C.gpfifo.offset,
                   (unsigned long long)C.user.offset, (unsigned long long)C.runlist.offset);
    return true;
}

void nouveau_cmd_diagnostics(char *out, size_t cap) {
    if (!out || !cap) return;
    uint32_t pinned = (C.user.live ? 1u : 0u) + (C.inst.live ? 1u : 0u) +
                      (C.runlist.live ? 1u : 0u) + (C.gpfifo.live ? 1u : 0u) +
                      (C.pushbuf.live ? 1u : 0u);
    snprintf(out, cap,
             "NVIDIA PFIFO: state=%s ch=%u pbdma=%u put=%u get=%u completed=%u "
             "failed_submits=%u pinned=%u selftest=%s; %s",
             C.wedged ? "wedged" : C.ready ? "ready" : "absent",
             C.chid, C.pbdma_nr, C.put_index, C.last_get, C.completed,
             C.failed_submits, pinned, C.selftest_passed ? "passed" : "not-passed", C.status);
}
