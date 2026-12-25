/* AMD GCN1..GCN4 PM4 packet encoder and GFX ring command processor stage.
 *
 * Uses the common GCN CP ring registers (CP_RB0_BASE/CNTL/WPTR/RPTR_ADDR,
 * CP_ME_CNTL) and a 16 KiB ring + 256 KiB indirect buffer + 4 KiB control
 * page resident in reserved VRAM.  PM4 packets: INDIRECT_BUFFER (0x32 on SI,
 * 0x3F on CIK+), EVENT_WRITE_EOP completion fence (dummy + real on CIK+ to
 * match Linux's cache-flush workaround), plus the pure PM4 header/builders.
 *
 * A submission is complete only when the GPU-written fence marker appears in
 * the VRAM control page.  On timeout the CP is halted, GRBM_SOFT_RESET is
 * pulsed, the ring is reinitialized and the batch is retried once; failure to
 * reset or confirm the retry marks the engine wedged and pins the resident
 * VRAM objects so the GPU can never see freed pages.  Physical CP microcode/
 * TLB validation remains pending; the ring self-test fails closed if the CP
 * does not execute the PM4 stream.  No 3D shader backend is claimed here. */
#include "kernel.h"
#include "amdgpu_internal.h"

#define MM_CP_RB0_BASE              0x3040
#define MM_CP_RB0_CNTL              0x3041
#define MM_CP_RB0_RPTR_ADDR         0x3043
#define MM_CP_RB0_RPTR_ADDR_HI      0x3044
#define MM_CP_RB0_WPTR              0x3045
#define MM_CP_RB0_BASE_HI           0x30B1
#define MM_CP_RB0_RPTR              0x21C0
#define MM_CP_RB_WPTR_DELAY         0x21C1
#define MM_CP_RB_VMID               0x3051
#define MM_CP_DEVICE_ID             0x304B
#define MM_CP_ENDIAN_SWAP           0x3050
#define MM_CP_ME_CNTL               0x21B6
#define MM_CP_STAT                  0x21A0
#define MM_GRBM_SOFT_RESET          0x2008
#define MM_GRBM_STATUS              0x2004
#define MM_GRBM_STATUS2             0x2002

#define CP_ME_HALT_BITS             ((1u << 28) | (1u << 26) | (1u << 24))
#define CP_RB0_RPTR_WR_ENA          (1u << 31)
#define CP_RESET_CP                 (1u << 0)
#define CP_RESET_RLC                (1u << 2)
#define CP_RESET_GFX_CP             ((1u << 16) | (1u << 17) | (1u << 18) | (1u << 19))

#define PKT3_OP_NOP                 0x10u
#define PKT3_OP_INDIRECT_SI         0x32u
#define PKT3_OP_INDIRECT_CIK        0x3Fu
#define PKT3_OP_EVENT_WRITE_EOP     0x47u
#define EOP_EVENT_CACHE_FLUSH_INV   0x514u     /* event type 0x14, index 5 */
#define EOP_ACTION_FLAGS            ((1u << 16) | (1u << 17))
#define EOP_TC_WB_ACTION            (1u << 15)
#define EOP_DATA_SEL_32BIT          (1u << 29)

#define CMD_RING_BYTES              (16u * 1024u)
#define CMD_RING_WORDS              (CMD_RING_BYTES / 4u)
#define CMD_IB_BYTES                (256u * 1024u)
#define CMD_CTL_BYTES               4096u
#define CMD_CTL_RPTR_OFF            0x000u
#define CMD_CTL_FENCE_OFF           0x100u
#define CMD_TIMEOUT_MAX_MS          5000u
#define CMD_WAIT_MAX_POLLS          4000000u

#define PM4_TYPE3                   0xC0000000u
#define PM4_INVALID                 0u

typedef struct {
    bool probed, ready, wedged, pinned;
    int gen;
    amdgpu_vram_obj_t ring, ib, ctl;
    uint32_t wptr;                 /* dword index in ring */
    uint32_t next_seq, last_fence;
    uint32_t submissions, completed, failed_submits;
    uint32_t resets, reset_attempts, reset_ok, retries;
    uint32_t cap_wptr, cap_rptr, cap_cp_stat, cap_grbm_status, cap_grbm_status2;
    uint32_t cap_me_cntl;
    char status[256];
} cmd_state_t;
static cmd_state_t C;

static void cmd_set_status(const char *fmt, ...) {
    va_list ap; va_start(ap, fmt);
    vsnprintf(C.status, sizeof C.status, fmt, ap);
    va_end(ap);
}
static uint32_t cmd_rd(uint32_t reg) { return amdgpu_mmio_read(AMDGPU_MM_REG(reg)); }
static void cmd_wr(uint32_t reg, uint32_t val) { amdgpu_mmio_write(AMDGPU_MM_REG(reg), val); }

/* ---------------- pure PM4 encoders ---------------- */
uint32_t amdgpu_pm4_pkt3(uint32_t opcode, uint32_t payload_dwords) {
    if (!payload_dwords || payload_dwords > 0x4000u) return PM4_INVALID;
    return PM4_TYPE3 |
           (((payload_dwords - 1u) & 0x3FFFu) << 16) |
           ((opcode & 0xFFu) << 8);
}
uint32_t amdgpu_pm4_nop(void) {
    return PM4_TYPE3 | (0x3FFFu << 16) | (PKT3_OP_NOP << 8);
}
uint32_t amdgpu_pm4_ib_opcode(int generation) {
    return generation == 1 ? PKT3_OP_INDIRECT_SI : PKT3_OP_INDIRECT_CIK;
}
bool amdgpu_pm4_emit_indirect(uint32_t *out, uint32_t cap_words, int generation,
                              uint64_t addr, uint32_t length_dw, uint32_t vmid,
                              uint32_t *out_words) {
    if (out_words) *out_words = 0;
    if (!out || cap_words < 4u || generation < 1 || generation > 4 || !length_dw ||
        (addr & 3u)) return false;
    uint32_t hdr = amdgpu_pm4_pkt3(amdgpu_pm4_ib_opcode(generation), 3);
    if (!hdr) return false;
    out[0] = hdr;
    out[1] = (uint32_t)(addr & ~3ull);
    out[2] = (uint32_t)((addr >> 32) & 0xFFFFu);
    out[3] = (length_dw & 0xFFFFFu) | ((vmid & 0xFu) << 24);
    if (out_words) *out_words = 4;
    return true;
}
static uint32_t eop_control(int generation) {
    uint32_t flags = EOP_EVENT_CACHE_FLUSH_INV | EOP_ACTION_FLAGS;
    if (generation >= 3) flags |= EOP_TC_WB_ACTION;
    return flags;
}
static bool eop_emit_one(uint32_t *out, uint32_t cap, uint32_t ctl,
                         uint64_t addr, uint32_t seq, uint32_t *n) {
    if (!out || cap < 6u || (addr & 3u)) return false;
    uint32_t hdr = amdgpu_pm4_pkt3(PKT3_OP_EVENT_WRITE_EOP, 5);
    if (!hdr) return false;
    out[0] = hdr;
    out[1] = ctl;
    out[2] = (uint32_t)(addr & ~3ull);
    out[3] = (uint32_t)(((addr >> 32) & 0xFFFFu) | EOP_DATA_SEL_32BIT);
    out[4] = seq;
    out[5] = 0;
    *n = 6u;
    return true;
}
bool amdgpu_pm4_emit_eop_fence(uint32_t *out, uint32_t cap_words, int generation,
                               uint64_t addr, uint32_t seq, uint32_t *out_words) {
    if (out_words) *out_words = 0;
    if (!out || generation < 1 || generation > 4 || (addr & 3u)) return false;
    uint32_t n = 0, total = 0;
    if (generation >= 2) {
        /* CIK+ workaround: dummy EOP with seq-1, then the real fence. */
        if (!eop_emit_one(out, cap_words, eop_control(generation), addr, seq - 1u, &n))
            return false;
        total += n;
        if (!eop_emit_one(out + total, cap_words - total, eop_control(generation), addr, seq, &n))
            return false;
        total += n;
    } else {
        if (!eop_emit_one(out, cap_words, eop_control(generation), addr, seq, &n))
            return false;
        total = n;
    }
    if (out_words) *out_words = total;
    return true;
}

/* ---------------- ring / CP helpers ---------------- */
static uint32_t ilog2_u32(uint32_t v) {
    uint32_t n = 0;
    if (!v) return 0;
    while (v > 1u) { v >>= 1; n++; }
    return n;
}
static uint32_t cp_rb0_cntl_value(int gen, uint32_t ring_bytes) {
    uint32_t rb_bufsz = ilog2_u32(ring_bytes / 8u);
    if (gen <= 2) {
        uint32_t page_bufsz = ilog2_u32(4096u / 8u); /* 9 */
        return (page_bufsz << 8) | (rb_bufsz & 0x3Fu);
    }
    return (rb_bufsz & 0x3Fu) |
           (((rb_bufsz - 2u) & 0x3Fu) << 8) |
           (3u << 15) |       /* MTYPE = 3 (system coherent) */
           (1u << 22);        /* MIN_IB_AVAILSZ = 1 */
}
static bool cmd_ring_program(void) {
    cmd_wr(MM_CP_ME_CNTL, CP_ME_HALT_BITS);
    if (C.gen >= 2) {
        cmd_wr(MM_CP_RB_VMID, 0);
        cmd_wr(MM_CP_DEVICE_ID, 1);
        cmd_wr(MM_CP_ENDIAN_SWAP, 0);
    }
    cmd_wr(MM_CP_RB_WPTR_DELAY, 0);
    uint32_t cntl = cp_rb0_cntl_value(C.gen, CMD_RING_BYTES);
    cmd_wr(MM_CP_RB0_CNTL, cntl);
    cmd_wr(MM_CP_RB0_CNTL, cntl | CP_RB0_RPTR_WR_ENA);
    cmd_wr(MM_CP_RB0_WPTR, 0);
    if (C.gen == 1) cmd_wr(MM_CP_RB0_RPTR, 0);
    uint64_t rptr_addr = C.ctl.mc_addr + CMD_CTL_RPTR_OFF;
    cmd_wr(MM_CP_RB0_RPTR_ADDR, (uint32_t)rptr_addr);
    cmd_wr(MM_CP_RB0_RPTR_ADDR_HI, (uint32_t)((rptr_addr >> 32) & 0xFFu));
    cmd_wr(MM_CP_RB0_CNTL, cntl);
    uint32_t rb_lo = (uint32_t)(C.ring.mc_addr >> 8);
    cmd_wr(MM_CP_RB0_BASE, rb_lo);
    if (C.gen >= 2) cmd_wr(MM_CP_RB0_BASE_HI, (uint32_t)(C.ring.mc_addr >> 40));
    cmd_wr(MM_CP_ME_CNTL, 0);
    (void)cmd_rd(MM_CP_RB0_WPTR);
    uint32_t back_base = cmd_rd(MM_CP_RB0_BASE);
    uint32_t back_cntl = cmd_rd(MM_CP_RB0_CNTL);
    if (back_base == 0xFFFFFFFFu || back_cntl == 0xFFFFFFFFu) return false;
    if (back_base != rb_lo || back_cntl != cntl) return false;
    return true;
}
static void cmd_capture_regs(void) {
    C.cap_wptr = cmd_rd(MM_CP_RB0_WPTR);
    C.cap_rptr = (uint32_t)(*(volatile uint32_t *)((const uint8_t *)C.ctl.backing +
                                                   CMD_CTL_RPTR_OFF));
    C.cap_cp_stat = cmd_rd(MM_CP_STAT);
    C.cap_grbm_status = cmd_rd(MM_GRBM_STATUS);
    C.cap_grbm_status2 = cmd_rd(MM_GRBM_STATUS2);
    C.cap_me_cntl = cmd_rd(MM_CP_ME_CNTL);
}
static bool cmd_reset_cp(void) {
    C.reset_attempts++;
    cmd_wr(MM_CP_ME_CNTL, CP_ME_HALT_BITS);
    (void)cmd_rd(MM_CP_ME_CNTL);
    uint32_t sr = cmd_rd(MM_GRBM_SOFT_RESET);
    if (sr == 0xFFFFFFFFu) return false;
    uint32_t bits = CP_RESET_CP | CP_RESET_RLC |
                    (C.gen >= 2 ? CP_RESET_GFX_CP : 0u);
    cmd_wr(MM_GRBM_SOFT_RESET, sr | bits);
    uint32_t ack = cmd_rd(MM_GRBM_SOFT_RESET);
    if (ack == 0xFFFFFFFFu) return false;
    cmd_wr(MM_GRBM_SOFT_RESET, sr & ~bits);
    ack = cmd_rd(MM_GRBM_SOFT_RESET);
    if (ack == 0xFFFFFFFFu) return false;
    memset(C.ring.backing, 0, C.ring.bytes);
    memset(C.ctl.backing, 0, C.ctl.bytes);
    C.wptr = 0;
    amdgpu_vram_flush();
    if (!cmd_ring_program()) return false;
    C.reset_ok++;
    return true;
}

static bool cmd_try_submit(const uint32_t *words, uint32_t nwords, uint32_t seq,
                           uint32_t timeout_ms) {
    if (!C.ring.live || !C.ib.live || !C.ctl.live) return false;
    uint32_t ib_words = C.ib.bytes / 4u;
    if (nwords >= ib_words || nwords + 16u > ib_words) return false;
    uint32_t *ib = (uint32_t *)C.ib.backing;
    if (nwords) memcpy(ib, words, (size_t)nwords * 4u);
    uint32_t fence_words = 0;
    if (!amdgpu_pm4_emit_eop_fence(ib + nwords, ib_words - nwords, C.gen,
                                   C.ctl.mc_addr + CMD_CTL_FENCE_OFF, seq,
                                   &fence_words) || !fence_words)
        return false;
    uint32_t total_ib = nwords + fence_words;
    uint32_t ring_words = C.ring.bytes / 4u;
    if ((uint32_t)(C.wptr - *(volatile uint32_t *)((const uint8_t *)C.ctl.backing +
                                                    CMD_CTL_RPTR_OFF)) >
        ring_words - 4u) return false;
    uint32_t *ring = (uint32_t *)C.ring.backing;
    uint32_t pkt[4], pn = 0;
    if (!amdgpu_pm4_emit_indirect(pkt, 4, C.gen, C.ib.mc_addr, total_ib, 0, &pn) || pn != 4)
        return false;
    uint32_t idx = C.wptr & (CMD_RING_WORDS - 1u);
    for (uint32_t i = 0; i < pn; i++) ring[(idx + i) & (CMD_RING_WORDS - 1u)] = pkt[i];
    uint32_t new_wptr = C.wptr + pn;
    volatile uint32_t *fence = (volatile uint32_t *)((uint8_t *)C.ctl.backing + CMD_CTL_FENCE_OFF);
    *fence = 0;
    __sync_synchronize();
    amdgpu_vram_flush();
    cmd_wr(MM_CP_RB0_WPTR, new_wptr);
    (void)cmd_rd(MM_CP_RB0_WPTR);
    uint32_t start = timer_ticks(), polls = 0;
    for (;;) {
        if (*fence == seq) {
            C.wptr = new_wptr;
            return true;
        }
        if ((uint32_t)(timer_ticks() - start) >= timeout_ms || ++polls >= CMD_WAIT_MAX_POLLS)
            break;
        __asm__ volatile("pause" ::: "memory");
    }
    cmd_capture_regs();
    return false;
}

bool amdgpu_cmd_submit_batch(const uint32_t *words, uint32_t nwords, uint32_t timeout_ms) {
    if (!C.ready || C.wedged) return false;
    if (!words || !nwords || nwords > (C.ib.bytes / 4u) - 16u) return false;
    if (timeout_ms == 0) timeout_ms = 2000u;
    if (timeout_ms > CMD_TIMEOUT_MAX_MS) timeout_ms = CMD_TIMEOUT_MAX_MS;
    uint32_t seq = ++C.next_seq;
    C.submissions++;
    if (cmd_try_submit(words, nwords, seq, timeout_ms)) {
        C.last_fence = seq;
        C.completed++;
        cmd_set_status("GCN%d GFX ring submit OK: seq=%u fence=%08x wptr=%u",
                       C.gen, seq, seq, C.wptr);
        return true;
    }
    C.failed_submits++;
    cmd_set_status("GCN%d GFX ring timeout seq=%u (wptr=%08x rptr=%08x CP_STAT=%08x GRBM=%08x/%08x); resetting",
                   C.gen, seq, C.cap_wptr, C.cap_rptr, C.cap_cp_stat,
                   C.cap_grbm_status, C.cap_grbm_status2);
    if (!cmd_reset_cp()) {
        C.wedged = true; C.pinned = true;
        cmd_set_status("GCN%d GFX ring reset failed after timeout seq=%u; engine wedged, resident VRAM pinned, CPU fallback retained",
                       C.gen, seq);
        return false;
    }
    C.resets++;
    C.retries++;
    if (cmd_try_submit(words, nwords, seq, timeout_ms)) {
        C.last_fence = seq;
        C.completed++;
        cmd_set_status("GCN%d GFX ring retry OK after reset: seq=%u fence=%08x wptr=%u",
                       C.gen, seq, seq, C.wptr);
        return true;
    }
    C.wedged = true; C.pinned = true;
    cmd_set_status("GCN%d GFX ring retry failed seq=%u (wptr=%08x rptr=%08x CP_STAT=%08x); engine wedged, resident VRAM pinned",
                   C.gen, seq, C.cap_wptr, C.cap_rptr, C.cap_cp_stat);
    return false;
}

bool amdgpu_cmd_ready(void) { return C.ready && !C.wedged; }
bool amdgpu_cmd_wedged(void) { return C.wedged; }
uint32_t amdgpu_cmd_last_fence(void) { return C.last_fence; }
const char *amdgpu_cmd_status(void) {
    return C.status[0] ? C.status : "amdgpu: cmd: not probed";
}

static void cmd_free_objects(void) {
    if (C.ring.live) amdgpu_vram_free(&C.ring);
    if (C.ib.live) amdgpu_vram_free(&C.ib);
    if (C.ctl.live) amdgpu_vram_free(&C.ctl);
}

bool amdgpu_cmd_probe(void) {
    memset(&C, 0, sizeof C);
    C.gen = amdgpu_generation();
    if (!amdgpu_mem_ready()) {
        cmd_set_status("GCN GFX ring unavailable: VRAM stage not ready");
        return false;
    }
    if (C.gen < 1 || C.gen > 4) {
        cmd_set_status("GCN GFX ring unavailable: generation %d not in GCN1..4", C.gen);
        return false;
    }
    if (!amdgpu_vram_alloc(&C.ring, CMD_RING_BYTES, AMDGPU_VRAM_PAGE) ||
        !amdgpu_vram_alloc(&C.ib, CMD_IB_BYTES, AMDGPU_VRAM_PAGE) ||
        !amdgpu_vram_alloc(&C.ctl, CMD_CTL_BYTES, AMDGPU_VRAM_PAGE)) {
        cmd_free_objects();
        cmd_set_status("GCN GFX ring unavailable: resident VRAM allocation failed");
        return false;
    }
    memset(C.ring.backing, 0, C.ring.bytes);
    memset(C.ib.backing, 0, C.ib.bytes);
    memset(C.ctl.backing, 0, C.ctl.bytes);
    amdgpu_vram_flush();
    C.probed = true;
    if (!cmd_ring_program()) {
        cmd_free_objects();
        C.probed = false;
        cmd_set_status("GCN%d GFX ring unavailable: CP ring register readback failed", C.gen);
        return false;
    }
    C.ready = true;
    uint32_t nop = amdgpu_pm4_nop();
    if (!amdgpu_cmd_submit_batch(&nop, 1, 2000u)) {
        C.ready = false;
        cmd_set_status("GCN%d GFX ring self-test failed; %s", C.gen, C.status);
        return false;
    }
    uint32_t selftest_fence = C.last_fence;
    C.completed = 0; /* do not report the bring-up self-test as a user draw */
    cmd_set_status("GCN%d GFX ring ready: %u KiB ring, %u KiB IB, fence=%08x (%u selftest), PM4+EOP; physical validation pending",
                   C.gen, CMD_RING_BYTES >> 10, CMD_IB_BYTES >> 10, selftest_fence, selftest_fence);
    return true;
}

void amdgpu_cmd_diagnostics(char *out, size_t cap) {
    if (!out || !cap) return;
    snprintf(out, cap,
             "AMD CMD: %s\n"
             "AMD CMD state: gen=%d probed=%d ready=%d wedged=%d pinned=%d ring=%llx ib=%llx ctl=%llx wptr=%u seq=%u last_fence=%08x submits=%u completed=%u failed=%u resets=%u/%u retries=%u\n"
             "AMD CMD timeout regs: wptr=%08x rptr=%08x CP_STAT=%08x GRBM_STATUS=%08x GRBM_STATUS2=%08x CP_ME_CNTL=%08x\n",
             amdgpu_cmd_status(), C.gen, C.probed ? 1 : 0, C.ready ? 1 : 0,
             C.wedged ? 1 : 0, C.pinned ? 1 : 0,
             (unsigned long long)C.ring.mc_addr, (unsigned long long)C.ib.mc_addr,
             (unsigned long long)C.ctl.mc_addr, C.wptr, C.next_seq, C.last_fence,
             C.submissions, C.completed, C.failed_submits, C.reset_ok, C.reset_attempts,
             C.retries, C.cap_wptr, C.cap_rptr, C.cap_cp_stat, C.cap_grbm_status,
             C.cap_grbm_status2, C.cap_me_cntl);
}
