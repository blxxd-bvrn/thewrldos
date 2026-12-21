/* Intel Gen9 RCS execlist submission probe (stage 3).
 *
 * Builds a minimal legal Gen9 logical context (22 pages with the gen9 RCS LRI
 * template, WABB, ring, HWSP, dummy PDP page and one batch), submits a
 * MI_STORE_DWORD_IMM + PIPE_CONTROL completion fence through ELSP, polls the
 * completion store and CSB without interrupts, and on timeout/diagnostics
 * runs a bounded RCS reset (RING_RESET_CTL + GEN6_GDRST) and retries once.
 * If recovery fails the engine is marked wedged; no further submissions are
 * made and the caller keeps CPU/display paths alive.
 *
 * All buffers live in normal low RAM mapped through the display-safe GGTT
 * allocator. No display register is written and no stolen/PPGTT memory is
 * used. Constants and sequences follow Linux i915 Gen9 (v6.6) / Skylake PRM.
 */
#include "kernel.h"
#include "intelgpu_internal.h"

#define RCS_RING_TAIL        0x2030u
#define RCS_RING_HEAD        0x2034u
#define RCS_RING_START       0x2038u
#define RCS_RING_CTL         0x203Cu
#define RCS_RING_RESET_CTL   0x20D0u
#define RCS_RING_MI_MODE     0x209Cu
#define RCS_RING_HWS_PGA     0x2080u
#define RCS_RING_IMR         0x20A8u
#define RCS_RING_EIR         0x20B0u
#define RCS_RING_EMR         0x20B4u
#define RCS_RING_ESR         0x20B8u
#define RCS_RING_IPEIR       0x2064u
#define RCS_RING_IPEHR       0x2068u
#define RCS_RING_MODE_GEN7   0x229Cu
#define RCS_RING_ELSP        0x2230u
#define RCS_RING_EXEC_LO     0x2234u
#define RCS_RING_EXEC_HI     0x2238u
#define RCS_CSB_BASE         0x2370u
#define RCS_CSB_PTR          0x23A0u
#define RCS_ACTHD            0x20C8u
#define RCS_GEN6_GDRST       0x941Cu
#define RCS_FAULT_REG        0x4094u
#define RCS_FAULT_TLB0       0x4B10u
#define RCS_FAULT_TLB1       0x4B14u
#define RCS_ERROR_GEN6       0x40A0u
#define RCS_SNB_GMCH         0x50u
#define RCS_FUSE2            0x9120u
#define RCS_EU_DISABLE(s)    (0x9134u + (uint32_t)(s) * 4u)
#define RCS_MOCS_CTRL_BASE   0xC800u   /* GEN9_GFX_MOCS(0..63) */
#define RCS_MOCS_L3CC_BASE   0xB020u   /* GEN9_LNCFCMOCS(0..31) */
#define RCS_MOCS_COUNT       64u
#define RCS_MOCS_L3CC_COUNT  32u
#define RCS_LRI_POSTED(count) (0x11001000u | ((2u * (uint32_t)(count) - 1u) & 0xFFu))

#define CTX_PAGES            22u
#define CTX_BYTES            (CTX_PAGES * 4096u)
#define RING_PAGES           4u
#define RING_BYTES           (RING_PAGES * 4096u)
#define RING_CTL_VALUE       (((RING_BYTES - 4096u) & 0x001FF000u) | 1u)
#define RING_TAIL_VALUE      0x18u
#define WABB_BYTES           0xC0u
#define WABB_CACHELINES      3u
#define WABB_SCRATCH_OFF     0x800u
#define BATCH_PAGE_OFF       0x000u
#define DATA_OFF             0x100u
#define COMPLETION_OFF       0x108u
#define DATA_MARKER          0x1234ABCDu
#define COMPLETION_MARKER    0xC0FFEE01u

#define CTX_DESC_FLAGS       0x10Du   /* valid | force restore | legacy 32b | privilege */
#define CTX_CTRL_ZEROED      0x000F0009u
#define INDIRECT_CTX_OFFSET  (0x26u << 6)
#define ELSP_WAIT_MS         200u
#define RESET_WAIT_MS        100u
#define RESET_PREP_MS        20u
#define WAIT_MAX_POLLS       4000000u

/* Persistent batch executor: a 128 KiB GGTT batch object whose last page is
 * reserved for the completion fence (page aligned => 8-byte aligned and bit 5
 * clear). The remaining 31 pages hold caller words plus the appended fence. */
#define EXEC_BATCH_BYTES     (128u * 1024u)
#define EXEC_FENCE_OFF       (EXEC_BATCH_BYTES - 4096u)
#define EXEC_BATCH_CMD_BYTES EXEC_FENCE_OFF
#define EXEC_APPEND_DWORDS   16u   /* 6 fence PC + 2 END + 8 NOOP padding */
#define EXEC_MAX_BATCH_WORDS ((EXEC_BATCH_CMD_BYTES / 4u) - EXEC_APPEND_DWORDS)
#define EXEC_TIMEOUT_MAX_MS  5000u
#define EXEC_WAIT_MAX_POLLS  WAIT_MAX_POLLS

typedef struct {
    bool probed, ok, wedged;
    char status[256];
    char reason[128];
    uint32_t ccid, rpcs, fuse2, slices, subslices;
    uint32_t ctx_ggtt, ring_ggtt, wabb_ggtt, batch_ggtt, hwsp_ggtt, pd_phys;
    uint32_t elsp_writes, csb_events, csb_done, csb_lo, csb_hi;
    uint32_t completion, data, reset_attempts, reset_ok, retries;
    uint32_t wait_ms, wait_polls;
    uint32_t head, tail, ctl, mi_mode, exec_lo, exec_hi, eir, esr, ipeir, ipehr, acthd, fault;
    uint32_t tries;
} cmd_state_t;

static cmd_state_t C;

/* Persistent executor objects, allocated lazily on the first submit_batch. */
typedef struct {
    bool initialized, pinned, pooled;
    intelgpu_gtt_obj_t ctx, ring, wabb, hwsp, pd, batch;
    uint32_t ccid, rpcs;
    uint32_t next_fence, last_fence;
    uint32_t submissions, resets, retries;
    uint32_t last_wait_ms, last_polls;
    uint32_t csb_events, csb_done, csb_lo, csb_hi;
    uint32_t elsp_writes;
    uint32_t batch_capacity;
    char status[160];
} cmd_exec_t;

static cmd_exec_t E;

static void cmd_exec_set_status(const char *fmt, ...) {
    va_list ap; va_start(ap, fmt);
    vsnprintf(E.status, sizeof E.status, fmt, ap);
    va_end(ap);
}

static void cmd_set_status(const char *fmt, ...) {
    va_list ap; va_start(ap, fmt);
    vsnprintf(C.status, sizeof C.status, fmt, ap);
    va_end(ap);
}
static void cmd_set_reason(const char *fmt, ...) {
    va_list ap; va_start(ap, fmt);
    vsnprintf(C.reason, sizeof C.reason, fmt, ap);
    va_end(ap);
}

#ifdef INTELGPU_HOST_TEST
void intelgpu_test_cmd_flush(void);
void intelgpu_test_cmd_invalidate(void);
static void cmd_cpu_flush(void) { intelgpu_test_cmd_flush(); }
static void cmd_invalidate(volatile void *p) { (void)p; intelgpu_test_cmd_invalidate(); }
#else
static void cmd_cpu_flush(void) { __asm__ volatile("wbinvd; mfence" ::: "memory"); __sync_synchronize(); }
static bool clflush_checked, clflush_ok;
static bool cpu_has_clflush(void) {
    if (clflush_checked) return clflush_ok;
    clflush_checked = true;
    uint32_t a, b, c, d;
    __asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(1), "c"(0));
    clflush_ok = (d & (1u << 19)) != 0;
    return clflush_ok;
}
static void cmd_invalidate(volatile void *p) {
    if (cpu_has_clflush()) __asm__ volatile("clflush (%0); mfence" :: "r"(p) : "memory");
    else __asm__ volatile("wbinvd; mfence" ::: "memory");
}
#endif

static int popcount8(uint32_t v) { int n = 0; while (v) { n += (int)(v & 1u); v >>= 1; } return n; }

static bool cmd_compute_rpcs(uint32_t *rpcs_out, uint32_t *fuse2_out, uint32_t *slices_out, uint32_t *subs_out) {
    uint32_t fuse2 = intelgpu_mmio_read(RCS_FUSE2);
    if (fuse2 == 0xFFFFFFFFu) return false;
    uint32_t slice_mask = (fuse2 >> 25) & 7u;
    uint32_t ss_disable = (fuse2 >> 20) & 0xFu;
    uint32_t max_ss = intelgpu_is_lp() ? 3u : 4u;
    uint32_t sub_mask = ((1u << max_ss) - 1u) & ~ss_disable;
    if (!slice_mask || !sub_mask) return false;
    int slices = popcount8(slice_mask);
    int total_subs = slices * popcount8(sub_mask);
    int total_eu = 0;
    for (int s = 0; s < 3; s++) {
        if (!(slice_mask & (1u << s))) continue;
        uint32_t eu_dis = intelgpu_mmio_read(RCS_EU_DISABLE(s));
        if (eu_dis == 0xFFFFFFFFu) return false;
        for (uint32_t ss = 0; ss < max_ss; ss++)
            if (sub_mask & (1u << ss)) total_eu += 8 - popcount8((eu_dis >> (ss * 8u)) & 0xFFu);
    }
    if (total_eu <= 0 || total_subs <= 0) return false;
    int eu_per_ss = (total_eu + total_subs - 1) / total_subs;
    if (eu_per_ss > 8) eu_per_ss = 8;
    uint32_t rpcs = 0;
    if (!intelgpu_is_lp() && slices > 1) rpcs |= 0x80000000u | (1u << 18) | ((uint32_t)(slices & 7) << 15);
    if (intelgpu_is_lp() && total_subs > 1) rpcs |= 0x80000000u | (1u << 11) | ((uint32_t)(total_subs & 7) << 8);
    if (eu_per_ss > 2) rpcs |= 0x80000000u | ((uint32_t)(eu_per_ss & 0xF) << 4) | (uint32_t)(eu_per_ss & 0xF);
    *rpcs_out = rpcs; *fuse2_out = fuse2;
    *slices_out = (uint32_t)slices; *subs_out = (uint32_t)total_subs;
    return true;
}

static bool cmd_wait_bit(uint32_t reg, uint32_t mask, bool set, uint32_t timeout_ms, uint32_t *last) {
    uint32_t start = timer_ticks(), polls = 0;
    for (;;) {
        uint32_t v = intelgpu_mmio_read(reg);
        polls++;
        if (last) *last = v;
        if (v == 0xFFFFFFFFu) return false;
        if (((v & mask) != 0) == set) return true;
        if ((uint32_t)(timer_ticks() - start) >= timeout_ms || polls >= WAIT_MAX_POLLS) return false;
        __asm__ volatile("pause" ::: "memory");
    }
}

static void cmd_fill_wabb(uint32_t *w, uint32_t scratch_ggtt, bool pooled) {
    uint8_t *b = (uint8_t *)w;
    memset(b, 0, 4096);
    uint32_t table[] = {
        0x04000000,
        0x12400002, 0x0000B118, scratch_ggtt, 0,
        0x11000001, 0x0000B118, 0x40600000,
        0x7A000004, 0x00100020, 0, 0, 0, 0,
        0x14C00002, 0x0000B118, scratch_ggtt, 0,
        0x7A000004, 0x08304000, 0x000000D0, 0, 0, 0,
        0x11000005, 0x00007014, 0x10000000, 0x00002088, 0x00020002, 0x00002090, 0x10001000, 0
    };
    for (size_t i = 0; i < ARRAY_LEN(table); i++) w[i] = table[i];
    if (pooled) {
        w[32] = 0x70050004; w[33] = 0x80000000; w[34] = 0x00777000;
        w[35] = 0; w[36] = 0; w[37] = 0;
        w[38] = 0x04000001;
    } else {
        w[32] = 0x04000001;
    }
    /* 48 dwords = 3 cachelines; loop above leaves padding as zero (MI_NOOP). */
}

/* Gen9 RCS MOCS/L3CC tables in the logical-context register-state page.
 * Values follow Linux i915's skl_mocs_table: index 0 uncached (0x09),
 * index 1 page-table (0x30), index 2 write-back (0x3B), 3..62 PTE fill,
 * index 63 L3-evict (0x37).  The 3D backend uses index 2 (WB).  These live
 * at the PRM's canonical page-1 offsets 0x600..0x980, after the 44-register
 * CS GPR block used by gen9_rcs_offsets. */
static void cmd_build_mocs(uint8_t *p) {
#define CW(off, val) (*(uint32_t *)(p + (off)) = (uint32_t)(val))
#define CREG(off, reg, val) do { CW((off), (reg)); CW((off) + 4u, (val)); } while (0)
    uint32_t mocs[RCS_MOCS_COUNT];
    for (uint32_t i = 0; i < RCS_MOCS_COUNT; i++) mocs[i] = 0x00000030u;
    mocs[0] = 0x00000009u;      /* I915_MOCS_UNCACHED */
    mocs[1] = 0x00000030u;      /* I915_MOCS_PTE */
    mocs[2] = 0x0000003Bu;      /* I915_MOCS_CACHED (WB) */
    mocs[63] = 0x00000037u;     /* L3 eviction entry */

    static const uint32_t tr_regs[6] = {
        0x4DE0u, 0x4DE4u, 0x4DE8u, 0x4DECu, 0x4DF0u, 0x4DF4u
    };
    CW(0x600, 0);                       /* MI_NOOP before LRI */
    CW(0x604, RCS_LRI_POSTED(70));      /* 64 GFX_MOCS + 6 TR regs */
    uint32_t off = 0x608u;
    for (uint32_t i = 0; i < RCS_MOCS_COUNT; i++) {
        CREG(off, RCS_MOCS_CTRL_BASE + i * 4u, mocs[i]);
        off += 8u;
    }
    for (uint32_t k = 0; k < 6u; k++) {
        CREG(off, tr_regs[k], 0u);
        off += 8u;
    }
    /* 0x838..0x840 NOOPs, 0x844/0x848 left as NOOP (preserve L3CNTLREG). */
    CW(0x850, 0);                       /* MI_NOOP before L3CC LRI */
    CW(0x854, RCS_LRI_POSTED(RCS_MOCS_L3CC_COUNT));
    uint32_t l3cc[RCS_MOCS_L3CC_COUNT];
    for (uint32_t j = 0; j < RCS_MOCS_L3CC_COUNT; j++) l3cc[j] = 0x00300030u;
    l3cc[0] = 0x00300010u;
    l3cc[31] = 0x00100030u;
    off = 0x858u;
    for (uint32_t j = 0; j < RCS_MOCS_L3CC_COUNT; j++) {
        CREG(off, RCS_MOCS_L3CC_BASE + j * 4u, l3cc[j]);
        off += 8u;
    }
    CW(0x980, 0x05000000u);             /* MI_BATCH_BUFFER_END */
#undef CREG
#undef CW
}

static void cmd_build_context(intelgpu_gtt_obj_t *ctx, intelgpu_gtt_obj_t *ring, intelgpu_gtt_obj_t *wabb,
                              intelgpu_gtt_obj_t *pd, uint32_t rpcs) {
    memset(ctx->backing, 0, ctx->bytes);
    uint8_t *p = (uint8_t *)ctx->backing + 0x1000;
#define CW(off, val) (*(uint32_t *)(p + (off)) = (uint32_t)(val))
#define CREG(off, reg, val) do { CW((off), (reg)); CW((off) + 4u, (val)); } while (0)
    CW(0x000, 0);
    CW(0x004, 0x1100101Bu);                   /* LRI(14, POSTED) */
    CREG(0x008, 0x2244, CTX_CTRL_ZEROED);
    CREG(0x010, 0x2034, 0);                   /* RING_HEAD */
    CREG(0x018, 0x2030, RING_TAIL_VALUE);     /* RING_TAIL */
    CREG(0x020, 0x2038, ring->ggtt_va);       /* RING_START */
    CREG(0x028, 0x203C, RING_CTL_VALUE);      /* RING_CTL */
    CREG(0x030, 0x2168, 0);
    CREG(0x038, 0x2140, 0);
    CREG(0x040, 0x2110, 0);
    CREG(0x048, 0x211C, 0);
    CREG(0x050, 0x2114, 0);
    CREG(0x058, 0x2118, 0);
    CREG(0x060, 0x21C0, 0);
    CREG(0x068, 0x21C4, wabb->ggtt_va | WABB_CACHELINES);
    CREG(0x070, 0x21C8, INDIRECT_CTX_OFFSET);
    CW(0x084, 0x11001011u);                   /* LRI(9, POSTED) */
    CREG(0x088, 0x23A8, 0);
    CREG(0x090, 0x228C, 0);
    CREG(0x098, 0x2288, (uint32_t)pd->phys);
    CREG(0x0A0, 0x2284, 0);
    CREG(0x0A8, 0x2280, (uint32_t)pd->phys);
    CREG(0x0B0, 0x227C, 0);
    CREG(0x0B8, 0x2278, (uint32_t)pd->phys);
    CREG(0x0C0, 0x2274, 0);
    CREG(0x0C8, 0x2270, (uint32_t)pd->phys);
    CW(0x104, 0x11000001u);                   /* LRI(1, 0) */
    CREG(0x108, 0x20C8, rpcs);
    CW(0x144, 0x11001057u);                   /* LRI(44, POSTED) */
    static const uint32_t regs11[11] = {
        0x2028, 0x209C, 0x20C0, 0x2178, 0x217C, 0x2358, 0x2170, 0x2150, 0x2154, 0x2158, 0x241C
    };
    uint32_t off = 0x148;
    for (int i = 0; i < 11; i++) {
        uint32_t val = regs11[i] == 0x209C ? 0x01000000u : 0u;   /* STOP_RING masked clear */
        CREG(off, regs11[i], val);
        off += 8u;
    }
    for (uint32_t i = 0; i < 32; i++) {
        CREG(off, 0x2600u + i * 4u, 0);
        off += 8u;
    }
    CREG(off, 0x2068, 0);
#undef CREG
#undef CW
    cmd_build_mocs(p);
    memset(ring->backing, 0, ring->bytes);
    uint32_t *r = (uint32_t *)ring->backing;
    r[0] = 0x04000001u;                       /* MI_ARB_ON_OFF | ENABLE */
    r[1] = 0x18800001u;                       /* MI_BATCH_BUFFER_START (GGTT, 3 DW) */
    r[2] = 0;                                 /* filled by caller after batch alloc */
    r[3] = 0;
    r[4] = 0x04000000u;                       /* MI_ARB_ON_OFF | DISABLE */
    r[5] = 0;
}

static void cmd_build_batch(intelgpu_gtt_obj_t *batch, intelgpu_gtt_obj_t *ring) {
    memset(batch->backing, 0, batch->bytes);
    uint8_t *b = (uint8_t *)batch->backing;
    uint32_t batch_ggtt = batch->ggtt_va + BATCH_PAGE_OFF;
    uint32_t data_ggtt = batch->ggtt_va + DATA_OFF;
    uint32_t comp_ggtt = batch->ggtt_va + COMPLETION_OFF;
    uint32_t *w = (uint32_t *)b;
    w[0] = 0x10400002u;                       /* MI_STORE_DWORD_IMM_GEN4 | GGTT */
    w[1] = data_ggtt; w[2] = 0; w[3] = DATA_MARKER;
    w[4] = 0x7A000004u;                       /* PIPE_CONTROL(len 6) */
    w[5] = 0x00141021u;                       /* CS stall, TLB, RT/depth/DC flush */
    w[6] = 0; w[7] = 0; w[8] = 0; w[9] = 0;
    w[10] = 0x7A000004u;                      /* PIPE_CONTROL post-sync QW write */
    w[11] = 0x01104080u;
    w[12] = comp_ggtt; w[13] = 0;
    w[14] = COMPLETION_MARKER; w[15] = 0;
    w[16] = 0x05000000u;                      /* MI_BATCH_BUFFER_END */
    w[17] = 0;
    uint32_t *rr = (uint32_t *)ring->backing;
    rr[2] = batch_ggtt;
    rr[3] = 0;
}

static bool cmd_reset_rcs(uint32_t hwsp_ggtt) {
    uint32_t last = 0;
    /* 1. Stop the command streamer. */
    intelgpu_mmio_write(RCS_RING_MI_MODE, 0x01000100u);
    (void)cmd_wait_bit(RCS_RING_MI_MODE, 1u << 9, true, RESET_WAIT_MS, &last);
    /* 2. Prepare engine reset handshake. */
    uint32_t ack = intelgpu_mmio_read(RCS_RING_RESET_CTL);
    if (ack == 0xFFFFFFFFu) return false;
    if (ack & 4u) {
        intelgpu_mmio_write(RCS_RING_RESET_CTL, 0x00040004u);
        if (!cmd_wait_bit(RCS_RING_RESET_CTL, 4u, true, RESET_PREP_MS, &last)) return false;
    } else if (!(ack & 2u)) {
        intelgpu_mmio_write(RCS_RING_RESET_CTL, 0x00010001u);
        if (!cmd_wait_bit(RCS_RING_RESET_CTL, 2u, true, RESET_PREP_MS, &last)) return false;
    }
    /* 3. Assert render-domain reset (twice, as Linux does on Gen9) and wait. */
    for (int i = 0; i < 2; i++) {
        intelgpu_mmio_write(RCS_GEN6_GDRST, 2u);
        if (!cmd_wait_bit(RCS_GEN6_GDRST, 2u, false, RESET_WAIT_MS, &last)) return false;
    }
    /* 4. Cancel the reset request. */
    intelgpu_mmio_write(RCS_RING_RESET_CTL, 0x00010000u);
    (void)intelgpu_mmio_read(RCS_RING_RESET_CTL);
    /* 5. Reinitialize the render engine and CSB pointer. */
    intelgpu_mmio_write(RCS_RING_MODE_GEN7, 0x80008000u);
    intelgpu_mmio_write(RCS_RING_MI_MODE, 0x01000000u);
    intelgpu_mmio_write(RCS_RING_HWS_PGA, hwsp_ggtt);
    (void)intelgpu_mmio_read(RCS_RING_HWS_PGA);
    intelgpu_mmio_write(RCS_RING_EIR, 0xFFFFFFFFu);
    intelgpu_mmio_write(RCS_RING_EMR, 0xFFFFFFFFu);
    (void)intelgpu_mmio_read(RCS_RING_ESR);
    intelgpu_mmio_write(RCS_CSB_PTR, 0xFFFF0505u);
    (void)intelgpu_mmio_read(RCS_CSB_PTR);
    intelgpu_gtt_flush();
    return true;
}

static void cmd_capture_error_regs(void) {
    C.head = intelgpu_mmio_read(RCS_RING_HEAD);
    C.tail = intelgpu_mmio_read(RCS_RING_TAIL);
    C.ctl = intelgpu_mmio_read(RCS_RING_CTL);
    C.mi_mode = intelgpu_mmio_read(RCS_RING_MI_MODE);
    C.exec_lo = intelgpu_mmio_read(RCS_RING_EXEC_LO);
    C.exec_hi = intelgpu_mmio_read(RCS_RING_EXEC_HI);
    C.eir = intelgpu_mmio_read(RCS_RING_EIR);
    C.esr = intelgpu_mmio_read(RCS_RING_ESR);
    C.ipeir = intelgpu_mmio_read(RCS_RING_IPEIR);
    C.ipehr = intelgpu_mmio_read(RCS_RING_IPEHR);
    C.acthd = intelgpu_mmio_read(RCS_ACTHD);
    C.fault = intelgpu_mmio_read(RCS_FAULT_REG);
}

static bool cmd_run_attempt(intelgpu_gtt_obj_t *ctx, intelgpu_gtt_obj_t *ring, intelgpu_gtt_obj_t *batch,
                            intelgpu_gtt_obj_t *hwsp, uint32_t ccid) {
    cmd_build_batch(batch, ring);
    cmd_cpu_flush();
    intelgpu_mmio_write(RCS_RING_MODE_GEN7, 0x80008000u);
    intelgpu_mmio_write(RCS_RING_MI_MODE, 0x01000000u);
    intelgpu_mmio_write(RCS_RING_HWS_PGA, hwsp->ggtt_va);
    (void)intelgpu_mmio_read(RCS_RING_HWS_PGA);
    intelgpu_mmio_write(RCS_RING_EIR, 0xFFFFFFFFu);
    intelgpu_mmio_write(RCS_RING_EMR, 0xFFFFFFFFu);
    (void)intelgpu_mmio_read(RCS_RING_ESR);
    intelgpu_mmio_write(RCS_RING_IMR, 0xFFFFFFFFu);
    intelgpu_mmio_write(RCS_CSB_PTR, 0xFFFF0505u);
    (void)intelgpu_mmio_read(RCS_CSB_PTR);
    /* ELSP order: Element1 high, Element1 low, Element0 high, Element0 low. */
    uint32_t desc_lo = ctx->ggtt_va | CTX_DESC_FLAGS;
    intelgpu_mmio_write(RCS_RING_ELSP, 0);
    intelgpu_mmio_write(RCS_RING_ELSP, 0);
    intelgpu_mmio_write(RCS_RING_ELSP, ccid);
    intelgpu_mmio_write(RCS_RING_ELSP, desc_lo);
    C.elsp_writes += 4;
    (void)intelgpu_mmio_read(RCS_RING_EXEC_LO);

    volatile uint32_t *data_ptr = (volatile uint32_t *)((uint8_t *)batch->backing + DATA_OFF);
    volatile uint32_t *comp_ptr = (volatile uint32_t *)((uint8_t *)batch->backing + COMPLETION_OFF);
    uint32_t sw_head = 5, start = timer_ticks(), polls = 0;
    bool done = false;
    for (;;) {
        cmd_invalidate((void *)comp_ptr);
        uint32_t comp = *comp_ptr;
        C.completion = comp;
        if (comp == COMPLETION_MARKER) {
            cmd_invalidate((void *)data_ptr);
            C.data = *data_ptr;
        }
        /* Drain CSB entries if the hardware write pointer advanced. */
        uint32_t ptr = intelgpu_mmio_read(RCS_CSB_PTR);
        if (ptr == 0xFFFFFFFFu) break;
        for (int k = 0; k < 6; k++) {
            uint32_t tail = ptr & 7u;
            if (tail == sw_head) break;
            sw_head = (sw_head + 1u) % 6u;
            uint32_t lo = intelgpu_mmio_read(RCS_CSB_BASE + sw_head * 8u);
            uint32_t hi = intelgpu_mmio_read(RCS_CSB_BASE + sw_head * 8u + 4u);
            if (lo == 0xFFFFFFFFu || hi == 0xFFFFFFFFu) break;
            C.csb_events++;
            if (hi == ccid) {
                C.csb_lo = lo; C.csb_hi = hi;
                if ((lo & ((1u << 4) | (1u << 3))) == ((1u << 4) | (1u << 3))) C.csb_done = 1;
            }
        }
        if (comp == COMPLETION_MARKER && C.data == DATA_MARKER) { done = true; break; }
        if ((uint32_t)(timer_ticks() - start) >= ELSP_WAIT_MS || ++polls >= WAIT_MAX_POLLS) break;
        __asm__ volatile("pause" ::: "memory");
    }
    C.wait_ms = (uint32_t)(timer_ticks() - start);
    C.wait_polls = polls;
    if (!done) cmd_capture_error_regs();
    return done;
}

static bool cmd_exec_addr_ok(const intelgpu_gtt_obj_t *o) {
    return o && o->mapped && o->backing && o->ggtt_va < 0x20000000u &&
           (o->ggtt_va & 0xFFFu) == 0;
}

static void cmd_exec_free_objects(void) {
    intelgpu_gtt_free(&E.batch);
    intelgpu_gtt_free(&E.pd);
    intelgpu_gtt_free(&E.hwsp);
    intelgpu_gtt_free(&E.wabb);
    intelgpu_gtt_free(&E.ring);
    intelgpu_gtt_free(&E.ctx);
}

/* A fresh probe (or re-probe) starts with no executor; release any old
 * lazily allocated objects before the new probe decides readiness. */
static void cmd_exec_reset_on_probe(void) {
    if (E.initialized) cmd_exec_free_objects();
    memset(&E, 0, sizeof E);
}

static bool cmd_exec_init(void) {
    if (E.initialized) return true;
    if (!intelgpu_cmd_ready() || C.wedged || !intelgpu_available()) return false;
    if (!intelgpu_gtt_selftest_passed()) return false;

    memset(&E, 0, sizeof E);
    if (!intelgpu_gtt_alloc(&E.ctx, CTX_BYTES, 4096) ||
        !intelgpu_gtt_alloc(&E.ring, RING_BYTES, 4096) ||
        !intelgpu_gtt_alloc(&E.wabb, 4096, 4096) ||
        !intelgpu_gtt_alloc(&E.hwsp, 4096, 4096) ||
        !intelgpu_gtt_alloc(&E.pd, 4096, 4096) ||
        !intelgpu_gtt_alloc(&E.batch, EXEC_BATCH_BYTES, 4096)) {
        cmd_exec_free_objects();
        memset(&E, 0, sizeof E);
        cmd_exec_set_status("submit: GGTT allocation failed (need 61 pages)");
        return false;
    }
    if (!cmd_exec_addr_ok(&E.ctx) || !cmd_exec_addr_ok(&E.ring) ||
        !cmd_exec_addr_ok(&E.wabb) || !cmd_exec_addr_ok(&E.hwsp) ||
        !cmd_exec_addr_ok(&E.pd) || !cmd_exec_addr_ok(&E.batch)) {
        cmd_exec_free_objects();
        memset(&E, 0, sizeof E);
        cmd_exec_set_status("submit: GGTT allocations are not below 512 MiB/4K aligned");
        return false;
    }
    E.ccid = C.ccid ? C.ccid : (0x200u | (intelgpu_device_id() & 0xFFu));
    E.rpcs = C.rpcs;
    E.pooled = intelgpu_is_lp() && C.subslices == 3u;
    E.batch_capacity = EXEC_MAX_BATCH_WORDS;
    E.initialized = true;
    return true;
}

static bool cmd_exec_attempt(const uint32_t *batch_words, uint32_t nwords,
                             uint32_t marker, uint32_t wait_ms) {
    intelgpu_gtt_obj_t *ctx = &E.ctx, *ring = &E.ring, *wabb = &E.wabb;
    intelgpu_gtt_obj_t *hwsp = &E.hwsp, *pd = &E.pd, *batch = &E.batch;

    /* Rebuild every GPU page from scratch on each attempt (including retry). */
    memset(wabb->backing, 0, 4096);
    memset(hwsp->backing, 0, 4096);
    memset(pd->backing, 0, 4096);
    cmd_fill_wabb((uint32_t *)wabb->backing, wabb->ggtt_va + WABB_SCRATCH_OFF, E.pooled);
    cmd_build_context(ctx, ring, wabb, pd, E.rpcs);

    memset(batch->backing, 0, batch->bytes);
    uint8_t *bb = (uint8_t *)batch->backing;
    uint32_t *w = (uint32_t *)bb;
    if (nwords) memcpy(w, batch_words, (size_t)nwords * 4u);
    uint32_t fence_ggtt = batch->ggtt_va + EXEC_FENCE_OFF;
    uint32_t o = nwords;
    w[o + 0] = 0x7A000004u;                   /* PIPE_CONTROL post-sync QW write */
    w[o + 1] = 0x01104080u;                   /* CS stall, GGTT, QW write */
    w[o + 2] = fence_ggtt;                    /* 8-byte aligned, bit 5 clear */
    w[o + 3] = 0;
    w[o + 4] = marker;
    w[o + 5] = 0;
    w[o + 6] = 0x05000000u;                   /* MI_BATCH_BUFFER_END */
    w[o + 7] = 0;
    for (uint32_t i = 8; i < EXEC_APPEND_DWORDS; i++) w[o + i] = 0;  /* NOOP padding */
    volatile uint32_t *fence_ptr = (volatile uint32_t *)(bb + EXEC_FENCE_OFF);
    *fence_ptr = 0;
    uint32_t *rr = (uint32_t *)ring->backing; /* cmd_build_context zeroed ring */
    rr[2] = batch->ggtt_va;
    rr[3] = 0;

    E.csb_events = 0; E.csb_done = 0; E.csb_lo = 0; E.csb_hi = 0;

    cmd_cpu_flush();
    intelgpu_mmio_write(RCS_RING_MODE_GEN7, 0x80008000u);
    intelgpu_mmio_write(RCS_RING_MI_MODE, 0x01000000u);
    intelgpu_mmio_write(RCS_RING_HWS_PGA, hwsp->ggtt_va);
    (void)intelgpu_mmio_read(RCS_RING_HWS_PGA);
    intelgpu_mmio_write(RCS_RING_EIR, 0xFFFFFFFFu);
    intelgpu_mmio_write(RCS_RING_EMR, 0xFFFFFFFFu);
    (void)intelgpu_mmio_read(RCS_RING_ESR);
    intelgpu_mmio_write(RCS_RING_IMR, 0xFFFFFFFFu);
    intelgpu_mmio_write(RCS_CSB_PTR, 0xFFFF0505u);
    (void)intelgpu_mmio_read(RCS_CSB_PTR);
    /* ELSP order: Element1 high, Element1 low, Element0 high, Element0 low. */
    uint32_t desc_lo = ctx->ggtt_va | CTX_DESC_FLAGS;
    intelgpu_mmio_write(RCS_RING_ELSP, 0);
    intelgpu_mmio_write(RCS_RING_ELSP, 0);
    intelgpu_mmio_write(RCS_RING_ELSP, E.ccid);
    intelgpu_mmio_write(RCS_RING_ELSP, desc_lo);
    E.elsp_writes += 4;
    (void)intelgpu_mmio_read(RCS_RING_EXEC_LO);

    uint32_t sw_head = 5, start = timer_ticks(), polls = 0;
    bool done = false;
    for (;;) {
        cmd_invalidate((void *)fence_ptr);
        uint32_t fence = *fence_ptr;
        bool mmio_dead = false;
        uint32_t ptr = intelgpu_mmio_read(RCS_CSB_PTR);
        if (ptr == 0xFFFFFFFFu) {
            mmio_dead = true;
        } else {
            for (int k = 0; k < 6; k++) {
                uint32_t tail = ptr & 7u;
                if (tail == sw_head) break;
                sw_head = (sw_head + 1u) % 6u;
                uint32_t lo = intelgpu_mmio_read(RCS_CSB_BASE + sw_head * 8u);
                uint32_t hi = intelgpu_mmio_read(RCS_CSB_BASE + sw_head * 8u + 4u);
                if (lo == 0xFFFFFFFFu || hi == 0xFFFFFFFFu) break;
                E.csb_events++;
                if (hi == E.ccid) {
                    E.csb_lo = lo; E.csb_hi = hi;
                    if ((lo & ((1u << 4) | (1u << 3))) == ((1u << 4) | (1u << 3))) E.csb_done = 1;
                }
            }
        }
        if (fence == marker) { done = true; break; }
        if (mmio_dead) break;
        if ((uint32_t)(timer_ticks() - start) >= wait_ms || ++polls >= EXEC_WAIT_MAX_POLLS) break;
        __asm__ volatile("pause" ::: "memory");
    }
    E.last_wait_ms = (uint32_t)(timer_ticks() - start);
    E.last_polls = polls;
    if (!done) cmd_capture_error_regs();
    return done;
}

bool intelgpu_cmd_submit_batch(const uint32_t *batch_words, uint32_t nwords, uint32_t timeout_ms) {
    if (!batch_words || !nwords || nwords > EXEC_MAX_BATCH_WORDS) {
        cmd_exec_set_status("submit: invalid batch pointer/length (%u words)", nwords);
        return false;
    }
    if (!intelgpu_cmd_ready() || C.wedged || !intelgpu_available()) {
        cmd_exec_set_status("submit: RCS not ready or engine wedged");
        return false;
    }
    if (!intelgpu_gtt_selftest_passed()) {
        cmd_exec_set_status("submit: GTT self-test has not passed");
        return false;
    }
    if (!cmd_exec_init()) return false;
    if (!intelgpu_forcewake_get()) {
        cmd_exec_set_status("submit: render forcewake failed");
        return false;
    }

    uint32_t wait_ms = timeout_ms ? timeout_ms : 1u;
    if (wait_ms > EXEC_TIMEOUT_MAX_MS) wait_ms = EXEC_TIMEOUT_MAX_MS;
    uint32_t marker = E.next_fence + 1u;
    if (!marker) marker = 1u;
    E.next_fence = marker;

    for (int attempt = 0; attempt < 2; attempt++) {
        if (cmd_exec_attempt(batch_words, nwords, marker, wait_ms)) {
            E.last_fence = marker;
            E.submissions++;
            cmd_exec_set_status("batch OK fence=%08x (%u ms, %u polls)",
                                marker, E.last_wait_ms, E.last_polls);
            (void)intelgpu_forcewake_put();
            return true;
        }
        cmd_set_reason("submit attempt %d timed out/failed (completion=%08x data=%08x exec=%08x esr=%08x)",
                       attempt + 1, C.completion, C.data, C.exec_lo, C.esr);
        if (attempt == 0) {
            E.resets++;
            C.reset_attempts++;
            if (!cmd_reset_rcs(E.hwsp.ggtt_va)) {
                C.wedged = true;
                E.pinned = true;
                cmd_exec_set_status("submit FAILED: %s; RCS reset handshake failed; engine wedged", C.reason);
                klog("intelgpu: %s", E.status);
                (void)intelgpu_forcewake_put();
                return false;
            }
            C.reset_ok = 1;
            E.retries++;
            continue;
        }
        C.wedged = true;
        E.pinned = true;
        cmd_exec_set_status("submit FAILED after reset/retry: %s; engine wedged", C.reason);
        klog("intelgpu: %s", E.status);
        (void)intelgpu_forcewake_put();
        return false;
    }
    (void)intelgpu_forcewake_put();
    return false;
}

uint32_t intelgpu_cmd_last_fence(void) { return E.last_fence; }

bool intelgpu_cmd_probe(void) {
    cmd_exec_reset_on_probe();
    memset(&C, 0, sizeof C);
    C.probed = true;
    intelgpu_gtt_obj_t ctx = {0}, ring = {0}, wabb = {0}, hwsp = {0}, pd = {0}, batch = {0};
    bool fw_held = false, objects_kept = false;
    if (!intelgpu_available()) { cmd_set_status("RCS probe: GPU probe not ready"); return false; }
    if (!intelgpu_gtt_selftest_passed()) { cmd_set_status("RCS probe skipped: GTT self-test has not passed"); return false; }
    if (!intelgpu_forcewake_get()) { cmd_set_status("RCS probe: render forcewake failed"); return false; }
    fw_held = true;
    if (!cmd_compute_rpcs(&C.rpcs, &C.fuse2, &C.slices, &C.subslices)) {
        cmd_set_status("RCS probe: GEN8_FUSE2/EU disable fuses unreadable or invalid");
        intelgpu_forcewake_put();
        return false;
    }

    /* Guard: do not queue behind an existing firmware/hardware execlist. */
    uint32_t exec = intelgpu_mmio_read(RCS_RING_EXEC_LO);
    if (exec == 0xFFFFFFFFu) { cmd_set_status("RCS probe: EXECLIST_STATUS unreadable"); goto done; }
    if (exec & ((1u << 3) | (1u << 4) | (1u << 17) | (1u << 18))) {
        cmd_set_status("RCS probe: render engine already has an active execlist context");
        goto done;
    }

    C.ccid = 0x200u | (intelgpu_device_id() & 0xFFu);
    if (!intelgpu_gtt_alloc(&ctx, CTX_BYTES, 4096) ||
        !intelgpu_gtt_alloc(&ring, RING_BYTES, 4096) ||
        !intelgpu_gtt_alloc(&wabb, 4096, 4096) ||
        !intelgpu_gtt_alloc(&hwsp, 4096, 4096) ||
        !intelgpu_gtt_alloc(&pd, 4096, 4096) ||
        !intelgpu_gtt_alloc(&batch, 4096, 4096)) {
        cmd_set_status("RCS probe: GGTT allocation failed (need 30 pages)");
        goto done_free;
    }
    if (ctx.ggtt_va >= 0x20000000u || ring.ggtt_va >= 0x20000000u || wabb.ggtt_va >= 0x20000000u ||
        hwsp.ggtt_va >= 0x20000000u || batch.ggtt_va >= 0x20000000u || (ring.ggtt_va & 0xFFFu) ||
        (ctx.ggtt_va & 0xFFFu)) {
        cmd_set_status("RCS probe: GGTT allocations are not below 512 MiB/4K aligned");
        goto done_free;
    }
    bool pooled = intelgpu_is_lp() && C.subslices == 3;
    C.ctx_ggtt = ctx.ggtt_va; C.ring_ggtt = ring.ggtt_va; C.wabb_ggtt = wabb.ggtt_va;
    C.batch_ggtt = batch.ggtt_va; C.hwsp_ggtt = hwsp.ggtt_va; C.pd_phys = (uint32_t)pd.phys;

    for (int attempt = 0; attempt < 2; attempt++) {
        C.tries = (uint32_t)(attempt + 1);
        /* Rebuild every GPU page from scratch on a retry after reset. */
        memset(wabb.backing, 0, 4096);
        memset(hwsp.backing, 0, 4096);
        memset(pd.backing, 0, 4096);
        cmd_fill_wabb((uint32_t *)wabb.backing, wabb.ggtt_va + WABB_SCRATCH_OFF, pooled);
        cmd_build_context(&ctx, &ring, &wabb, &pd, C.rpcs);
        if (cmd_run_attempt(&ctx, &ring, &batch, &hwsp, C.ccid)) {
            C.ok = true;
            cmd_set_status("RCS execlist probe PASSED: data=%08x completion=%08x CSB %s (attempt %u, %u ms, %u polls)",
                           C.data, C.completion, C.csb_done ? "done" : "not observed", C.tries, C.wait_ms, C.wait_polls);
            klog("intelgpu: %s; RPCS=%08x fuse2=%08x slices=%u subslices=%u ctx=%08x ring=%08x wabb=%08x batch=%08x",
                 C.status, C.rpcs, C.fuse2, C.slices, C.subslices, C.ctx_ggtt, C.ring_ggtt, C.wabb_ggtt, C.batch_ggtt);
            if (C.csb_done) {
                objects_kept = false;   /* safe to unmap after confirmed retirement */
            } else {
                objects_kept = true;    /* keep buffers pinned if retirement unconfirmed */
            }
            goto done_free;
        }
        cmd_set_reason("attempt %d timed out/failed (completion=%08x data=%08x exec=%08x esr=%08x)",
                       attempt + 1, C.completion, C.data, C.exec_lo, C.esr);
        if (attempt == 0) {
            C.reset_attempts++;
            if (!cmd_reset_rcs(hwsp.ggtt_va)) {
                C.wedged = true;
                cmd_set_status("RCS probe FAILED: %s; RCS reset handshake failed; engine wedged", C.reason);
                klog("intelgpu: %s", C.status);
                objects_kept = true;
                goto done_free;
            }
            C.reset_ok = 1;
            C.csb_done = 0; C.csb_events = 0;
            C.completion = 0; C.data = 0;
            continue;
        }
        C.wedged = true;
        cmd_set_status("RCS probe FAILED after reset/retry: %s; engine wedged, no further submission", C.reason);
        klog("intelgpu: %s", C.status);
        objects_kept = true;
        goto done_free;
    }

done_free:
    if (!objects_kept) {
        intelgpu_gtt_free(&batch); intelgpu_gtt_free(&pd); intelgpu_gtt_free(&hwsp);
        intelgpu_gtt_free(&wabb); intelgpu_gtt_free(&ring); intelgpu_gtt_free(&ctx);
    }
done:
    if (fw_held) (void)intelgpu_forcewake_put();
    return C.ok;
}

bool intelgpu_cmd_ready(void) { return C.ok && !C.wedged; }
bool intelgpu_cmd_wedged(void) { return C.wedged; }
const char *intelgpu_cmd_status(void) { return C.status[0] ? C.status : "RCS probe: not run"; }
uint32_t intelgpu_cmd_rpcs(void) { return C.rpcs; }

void intelgpu_cmd_diagnostics(char *out, size_t cap) {
    if (!out || !cap) return;
    if (!C.probed) {
        snprintf(out, cap,
            "Intel RCS: not probed\n"
            "Intel RCS exec: initialized=%u last_fence=%08x batch_bytes=%u wedged=%u\n",
            E.initialized ? 1u : 0u, E.last_fence, (uint32_t)EXEC_BATCH_BYTES, C.wedged ? 1u : 0u);
        return;
    }
    int n = snprintf(out, cap,
        "Intel RCS: %s\n"
        "Intel RCS exec: initialized=%u last_fence=%08x batch_bytes=%u wedged=%u\n",
        C.status, E.initialized ? 1u : 0u, E.last_fence, (uint32_t)EXEC_BATCH_BYTES,
        C.wedged ? 1u : 0u);
    if (n < 0 || (size_t)n >= cap) return;
    if (cap >= 380u) {
        snprintf(out + n, cap - (size_t)n,
            "Intel RCS state: ccid=%04x rpcs=%08x fuse2=%08x slices=%u subslices=%u elsp_writes=%u csb_events=%u csb_done=%u completion=%08x data=%08x resets=%u ok=%u\n",
            C.ccid, C.rpcs, C.fuse2, C.slices, C.subslices, C.elsp_writes,
            C.csb_events, C.csb_done, C.completion, C.data, C.reset_attempts, C.reset_ok);
    } else {
        /* Keep the aggregate intelgpu_diagnostics() line buffer (320 bytes)
         * from truncating the dynamic state/fence fields in tight callers. */
        snprintf(out + n, cap - (size_t)n,
            "Intel RCS state: ccid=%04x rpcs=%08x elsp_writes=%u csb_events=%u csb_done=%u completion=%08x data=%08x resets=%u ok=%u\n",
            C.ccid, C.rpcs, C.elsp_writes, C.csb_events, C.csb_done,
            C.completion, C.data, C.reset_attempts, C.reset_ok);
    }
}
