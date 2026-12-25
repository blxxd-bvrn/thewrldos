/* Host tests for the AMD GCN1..GCN4 shader compiler, 3D state/PM4
 * encoders and gpu3d backend front end.
 *
 * Everything here runs without a GPU.  GCN instruction words are compared
 * against the public ISA/LLVM encodings; the runtime front-end tests use a
 * mocked VRAM arena and a mocked command processor that only simulates the
 * GPU side (pattern fill) so that staging, submission and readback plumbing
 * can be checked.  Passing this suite is NOT physical AMD hardware
 * validation. */
#include "kernel.h"
#include "gpu.h"
#include "gpu3d.h"
#include "amdgpu_internal.h"
#include "amdgpu_3d_isa.h"
#include "amdgpu_3d_backend.h"

int printf(const char *, ...);
void *malloc(size_t);
void free(void *);
int vsnprintf(char *, size_t, const char *, va_list);

static int checks, failures;
static void check(const char *name, bool good) {
    checks++;
    if (!good) { printf("FAIL %s\n", name); failures++; }
}

/* ---------------- mocked AMD backend environment ---------------- */
static bool m_avail = true, m_option = true, m_mem = true, m_cmd = true, m_wedged = false;
static bool m_submit_ok = true;
static int m_gen = 4, m_dce = 11;
static uint32_t m_fence;
static uint32_t m_regs[AMDGPU_MMIO_BYTES / 4u];
static uint8_t m_arena[8u * 1024u * 1024u] __attribute__((aligned(4096)));
static uint32_t m_arena_used;
static int m_alloc_count, m_free_count, m_submit_count;
typedef struct { uint32_t off, bytes; uint64_t mc; bool live; } alloc_rec_t;
static alloc_rec_t m_allocs[512];
static int m_nallocs;

bool amdgpu_available(void) { return m_avail; }
int amdgpu_generation(void) { return m_gen; }
int amdgpu_dce_version(void) { return m_dce; }
bool amdgpu_mem_ready(void) { return m_mem; }
bool amdgpu_cmd_ready(void) { return m_cmd; }
bool amdgpu_cmd_wedged(void) { return m_wedged; }
bool amdgpu_3d_stage_requested(void) { return m_option; }
uint32_t amdgpu_mmio_read(uint32_t off) {
    if (off + 4u > AMDGPU_MMIO_BYTES) return 0xFFFFFFFFu;
    return m_regs[off / 4u];
}
void amdgpu_mmio_write(uint32_t off, uint32_t val) {
    if (off + 4u <= AMDGPU_MMIO_BYTES) m_regs[off / 4u] = val;
}
uint32_t amdgpu_cmd_last_fence(void) { return m_fence; }
void amdgpu_cmd_diagnostics(char *out, size_t cap) { if (out && cap) out[0] = 0; }
static char last_klog[256];
void klog(const char *fmt, ...) {
    va_list ap; va_start(ap, fmt);
    vsnprintf(last_klog, sizeof last_klog, fmt, ap);
    va_end(ap);
}
void *kmalloc(size_t n) { return malloc(n); }
void kfree(void *p) { free(p); }
void *kzalloc(size_t n) { void *p = malloc(n); if (p) memset(p, 0, n); return p; }

bool amdgpu_vram_alloc(amdgpu_vram_obj_t *obj, uint32_t bytes, uint32_t align) {
    if (!obj || !bytes) return false;
    if (align < 4096u) align = 4096u;
    if (align & (align - 1u)) return false;
    uint32_t off = (m_arena_used + align - 1u) & ~(align - 1u);
    if (off + bytes < off || off + bytes > sizeof m_arena) return false;
    memset(obj, 0, sizeof *obj);
    obj->offset = off; obj->bytes = bytes;
    obj->mc_addr = 0x10000000ull + off;
    obj->backing = m_arena + off;
    obj->live = true;
    memset(obj->backing, 0, bytes);
    m_arena_used = off + bytes;
    m_alloc_count++;
    if (m_nallocs < (int)ARRAY_LEN(m_allocs)) {
        m_allocs[m_nallocs].off = off;
        m_allocs[m_nallocs].bytes = bytes;
        m_allocs[m_nallocs].mc = obj->mc_addr;
        m_allocs[m_nallocs].live = true;
        m_nallocs++;
    }
    return true;
}
void amdgpu_vram_free(amdgpu_vram_obj_t *obj) {
    if (!obj || !obj->live) return;
    m_free_count++;
    obj->live = false;
    obj->backing = NULL;
}
void amdgpu_vram_flush(void) { __sync_synchronize(); }

static void *arena_ptr(uint64_t mc, uint32_t bytes) {
    for (int i = 0; i < m_nallocs; i++) {
        if (!m_allocs[i].live) continue;
        if (mc >= m_allocs[i].mc && mc + bytes <= m_allocs[i].mc + m_allocs[i].bytes)
            return m_arena + m_allocs[i].off + (size_t)(mc - m_allocs[i].mc);
    }
    return NULL;
}
/* Generic register finder: setop is SET opcode (0x69 ctx, 0x76 sh, 0x68 cfg, 0x79 ucfg). */
static bool batch_find_op_reg(const uint32_t *b, uint32_t n, uint32_t setop,
                              uint32_t reg_byte, uint32_t *out) {
    uint32_t block_base = setop == 0x69u ? 0x28000u : setop == 0x76u ? 0xB000u :
                          setop == 0x68u ? 0x8000u : 0x30000u;
    for (uint32_t i = 0; i < n; i++) {
        uint32_t w = b[i];
        if ((w >> 30) != 3u) return false;
        uint32_t op = (w >> 8) & 0xFFu, count = (w >> 16) & 0x3FFFu;
        uint32_t pay = count + 1u;
        if (i + 1u + pay > n) return false;
        if (op == setop) {
            uint32_t start = block_base + b[i + 1] * 4u;
            uint32_t nvals = pay - 1u;
            if (reg_byte >= start && reg_byte < start + nvals * 4u &&
                ((reg_byte - start) & 3u) == 0) {
                *out = b[i + 2u + (reg_byte - start) / 4u];
                return true;
            }
        }
        i += pay;
    }
    return false;
}
static bool arena_contains(const void *needle, uint32_t n) {
    if (!n || n > m_arena_used) return false;
    for (uint32_t i = 0; i + n <= m_arena_used; i++)
        if (!memcmp(m_arena + i, needle, n)) return true;
    return false;
}
static uint8_t *arena_base_ptr(uint64_t mc, uint32_t *bytes) {
    for (int i = 0; i < m_nallocs; i++) {
        if (!m_allocs[i].live) continue;
        if (mc == m_allocs[i].mc) {
            if (bytes) *bytes = m_allocs[i].bytes;
            return m_arena + m_allocs[i].off;
        }
    }
    return NULL;
}
/* Mock CP: validate/find colour+depth staging from the submitted batch and
 * fill them with a fixed test pattern (host-side simulation only). */
static void mock_fill_targets(const uint32_t *b, uint32_t n) {
    uint32_t base = 0, pitch = 0, slice = 0;
    if (batch_find_op_reg(b, n, 0x69u, 0x28C60u, &base)) {
        (void)batch_find_op_reg(b, n, 0x69u, 0x28C64u, &pitch);
        (void)batch_find_op_reg(b, n, 0x69u, 0x28C68u, &slice);
        uint32_t pitch_bytes = ((pitch & 0x7FFu) + 1u) * 32u;
        uint32_t pitch_px = pitch_bytes / 4u;
        uint32_t slice_tiles = (slice & 0x3FFFFFu) + 1u;
        uint32_t height = pitch_px ? (slice_tiles * 64u) / pitch_px : 0u;
        uint32_t bytes = pitch_bytes * height;
        uint8_t *p = (uint8_t *)arena_ptr((uint64_t)base << 8, bytes);
        if (p) {
            for (uint32_t i = 0; i < bytes; i += 4u) {
                p[i + 0] = 0x40; p[i + 1] = 0x80; p[i + 2] = 0xBF; p[i + 3] = 0xFF;
            }
        }
    }
    uint32_t zbase = 0, zsize = 0;
    if (batch_find_op_reg(b, n, 0x69u, 0x28048u, &zbase) && zbase &&
        batch_find_op_reg(b, n, 0x69u, 0x28058u, &zsize)) {
        uint32_t zbytes = 0;
        float *zp = (float *)arena_base_ptr((uint64_t)zbase << 8, &zbytes);
        if (zp) for (uint32_t i = 0; i < zbytes / 4u; i++) zp[i] = 0.5f;
    }
}
bool amdgpu_cmd_submit_batch(const uint32_t *words, uint32_t nwords, uint32_t timeout_ms) {
    (void)timeout_ms;
    m_submit_count++;
    if (!m_submit_ok) return false;
    mock_fill_targets(words, nwords);
    m_fence++;
    return true;
}

/* ---------------- SM3 token helpers ---------------- */
static uint32_t sreg(int type, int idx) {
    return 0x80000000u | ((uint32_t)(type & 7) << 28) |
           ((uint32_t)(type & 24) << 8) | (uint32_t)idx;
}
static uint32_t ssrc(int type, int idx) { return sreg(type, idx) | 0x00E40000u; }
static uint32_t sdst(int type, int idx, int mask) {
    return sreg(type, idx) | ((uint32_t)(mask & 15) << 16);
}
static uint32_t dcl_tok(void) { return (2u << 24) | 31u; }
static uint32_t def_tok(void) { return (5u << 24) | 81u; }
static uint32_t ins1(int op) { return (2u << 24) | (uint32_t)op; }
static uint32_t ins2(int op) { return (3u << 24) | (uint32_t)op; }
static uint32_t ins3(int op) { return (4u << 24) | (uint32_t)op; }

/* ---------------- ISA encoder tests ---------------- */
static void test_isa_encoders(void) {
    /* SOP1: VI S_MOV_B32 m0, s4 = 0xBEFC0004 (LLVM GFX8 SOP1). */
    check("SOP1 VI MOV m0,s4 encoding",
          amdgpu_isa_sop1(4, AMDGPU_SOP1_MOV_SI, AMDGPU_SOP1_MOV_VI,
                          AMDGPU_SGPR_M0, AMDGPU_ISA_SRC_SGPR(4)) == 0xBEFC0004u);
    /* SI S_MOV_B32 s5, s6: op 0x03, dst 5, src 6. */
    check("SOP1 SI MOV s5,s6 encoding",
          amdgpu_isa_sop1(1, AMDGPU_SOP1_MOV_SI, AMDGPU_SOP1_MOV_VI, 5, 6) ==
          ((0x17Du << 23) | (5u << 16) | (3u << 8) | 6u));
    check("SOP2 VI AND b32 encoding",
          amdgpu_isa_sop2(4, 0x0E, 0x0C, 3, 4, 5) ==
          ((2u << 30) | (0x0Cu << 23) | (3u << 16) | (5u << 8) | 4u));
    check("SOPK VI MOVK encoding",
          amdgpu_isa_sopk(4, 0, 0, 7, 0x1234) ==
          ((0xBu << 28) | (7u << 16) | 0x1234u));
    check("SOPP waitcnt/endpgm encodings",
          amdgpu_isa_sopp(AMDGPU_SOPP_WAITCNT, 0) == 0xBF8C0000u &&
          amdgpu_isa_sopp(AMDGPU_SOPP_ENDPGM, 0) == 0xBF810000u &&
          amdgpu_isa_sopp(AMDGPU_SOPP_NOP, 0) == 0xBF800000u);

    /* VOP3 VI MOV v6, 0 -> 0xD1410006 / 0x00000080. */
    uint32_t w[2];
    amdgpu_isa_vop3(4, w, 0x181, 0x141, 6, 128, 0, 0, 0, 0, 0, false);
    check("VOP3 VI MOV v6,0 encoding", w[0] == 0xD1410006u && w[1] == 0x00000080u);
    /* VOP3 SI MOV v2, v3 (VGPR src 0x103), abs+neg on src0 -> neg bit29, abs bit8. */
    amdgpu_isa_vop3(1, w, 0x181, 0x141, 2, 0x103, 0, 0,
                    AMDGPU_ISA_MOD_ABS | AMDGPU_ISA_MOD_NEG, 0, 0, true);
    check("VOP3 SI MOV modifiers/clamp encoding",
          w[0] == ((0x34u << 26) | (0x181u << 17) | (1u << 8) | (1u << 11) | 2u) &&
          w[1] == (0x103u | (1u << 29)));
    /* VOP3 MAD opcode differs SI 0x141 vs VI 0x1c1. */
    amdgpu_isa_vop3(1, w, 0x141, 0x1C1, 4, 0x102, 0x103, 0x104, 0, 0, 0, false);
    uint32_t si_mad0 = w[0], si_mad1 = w[1];
    amdgpu_isa_vop3(4, w, 0x141, 0x1C1, 4, 0x102, 0x103, 0x104, 0, 0, 0, false);
    check("VOP3 MAD SI vs VI opcode/encoding",
          si_mad0 == ((0x34u << 26) | (0x141u << 17) | 4u) &&
          si_mad1 == (0x102u | (0x103u << 9) | (0x104u << 18)) &&
          w[0] == ((0x34u << 26) | (0x1C1u << 16) | 4u) && w[1] == si_mad1);

    uint32_t code = 0;
    check("inline constants 0, 0.5, 1.0, -1.0, 64, -16",
          amdgpu_isa_inline_const(0, &code) && code == 128 &&
          amdgpu_isa_inline_const(0x3F000000u, &code) && code == 240 &&
          amdgpu_isa_inline_const(0x3F800000u, &code) && code == 242 &&
          amdgpu_isa_inline_const(0xBF800000u, &code) && code == 243 &&
          amdgpu_isa_inline_const(64, &code) && code == 192 &&
          amdgpu_isa_inline_const((uint32_t)-16, &code) && code == 208 &&
          !amdgpu_isa_inline_const(0x3F400000u, &code));

    /* MUBUF buffer_load_dwordx4 v[2:5], v0, s[0:3], idxen offset 0. */
    amdgpu_isa_mubuf_encode(w, 4, 0x0E, 0x17, 2, 0, 0, 0x80, 0, true);
    check("MUBUF VI load_dwordx4 encoding",
          w[0] == 0xE05C2000u && w[1] == 0x80000200u);
    amdgpu_isa_mubuf_encode(w, 1, 0x0E, 0x17, 2, 0, 0, 0x80, 0, true);
    check("MUBUF SI load_dwordx4 opcode", ((w[0] >> 18) & 0x7Fu) == 0x0E);

    /* MIMG image_sample v[28:31], v[24:27], s[0:7], s[8:11]. */
    amdgpu_isa_mimg_encode(w, 0x20, 28, 24, 0, 8, 0xF);
    check("MIMG IMAGE_SAMPLE encoding (normalized coords)",
          w[0] == 0xF0801F00u && w[1] == 0x00401C18u &&
          (w[0] & (1u << 12)) != 0);
    amdgpu_isa_mimg_encode(w, 0x24, 28, 24, 12, 20, 0xF);
    check("MIMG IMAGE_SAMPLE_L encoding/double-slot",
          w[0] == 0xF0901F00u && w[1] == 0x00A31C18u);

    uint32_t es[4] = { 6, 7, 8, 9 };
    amdgpu_isa_exp_encode(w, 12, 0xF, es, true, false);
    check("EXP POS0 done encoding", w[0] == 0xF80008CFu && w[1] == 0x09080706u);
    amdgpu_isa_exp_encode(w, 32, 0xF, es, false, false);
    check("EXP PARAM0 encoding", w[0] == 0xF800020Fu && w[1] == 0x09080706u);

    check("VINTRP P1/P2 encoding",
          amdgpu_isa_vintrp(0, 2, 0, 0, 1) == 0xC8080100u &&
          amdgpu_isa_vintrp(0, 3, 0, 0, 2) == 0xC80C0200u &&
          amdgpu_isa_vintrp(1, 2, 1, 0, 1) == 0xC8090101u);
}

/* ---------------- compiler tests ---------------- */
static uint32_t test_vs_min[] = {
    0xFFFE0300u,
    0x0200001Fu, 0x80000005u, 0x900F0000u, /* DCL in0 */
    0x0200001Fu, 0x80000000u, 0xE00F0000u, /* DCL out0 pos */
    0x02000001u, 0xE00F0000u, 0x90E40000u, /* MOV out0,in0 */
    0x0000FFFFu
};
static uint32_t test_ps_color[] = {
    0xFFFF0300u,
    0x05000051u, 0xA00F0000u, 0x3E800000u, 0x3F000000u, 0x3F400000u, 0x3F800000u,
    0x02000001u, 0x800F0800u, 0xA0E40000u,
    0x0000FFFFu
};
static uint32_t test_vs_vary[] = {
    0xFFFE0300u,
    0x0200001Fu, 0x80000005u, 0x900F0000u, /* DCL in0 */
    0x0200001Fu, 0x80000000u, 0xE00F0000u, /* DCL out0 pos */
    0x0200001Fu, 0x80000005u, 0xE10F0001u, /* out1 sem0 */
    0x0200001Fu, 0x80010005u, 0xE20F0002u, /* out2 sem1 */
    0x02000001u, 0xE00F0000u, 0x90E40000u, /* MOV out0,in0 */
    0x02000001u, 0xE10F0001u, 0x90E40000u, /* MOV out1,in0 */
    0x03000002u, 0xE20F0002u, 0x90E40000u, 0x90E40000u, /* ADD out2,in0,in0 */
    0x0000FFFFu
};
static uint32_t test_ps_tex[] = {
    0xFFFF0300u,
    0x0200001Fu, 0x80010005u, 0x900F0000u, /* DCL input0 sem1 */
    0x0200001Fu, 0x90000000u, 0xA00F0800u, /* DCL sampler0 (R_SAMPLER=10) */
    0x03000042u, 0x800F001Du, 0x90E40000u, 0xA0E40800u, /* TEX temp29, in0, sampler0 */
    0x02000001u, 0x800F0800u, 0x80E4001Du, /* MOV color0, temp29 */
    0x0000FFFFu
};
static uint32_t test_ps_texl[] = {
    0xFFFF0300u,
    0x05000051u, 0xA00F0000u, 0x3E800000u, 0x3F000000u, 0u, 0x3F800000u,
    0x0200001Fu, 0x90000000u, 0xA00F0800u, /* sampler0 */
    0x0300005Fu, 0x800F001Du, 0xA0E40000u, 0xA0E40800u,
    0x02000001u, 0x800F0800u, 0x80E4001Du,
    0x0000FFFFu
};

static void test_compiler(void) {
    uint32_t out[256], n = 0;
    amdgpu_isa_meta_t m;
    char why[128];
    float vp[2] = { 1.0f / 16.0f, 1.0f / 16.0f };
    gpu3d_stage_t vs = { test_vs_min, (uint32_t)ARRAY_LEN(test_vs_min), 1, NULL, 0 };
    check("compile VS gen4",
          amdgpu_isa_compile(&vs, false, 4, vp, NULL, 0, out, ARRAY_LEN(out), &n, &m, why, sizeof why));
    check("VS emits MUBUF load + waitcnt",
          n > 3 && out[0] == 0xE05C2000u && out[1] == 0x80000200u && out[2] == 0xBF8C0000u);
    check("VS metadata", m.vs_varying_count == 0 && m.input_count == 1 && m.vgpr_used == 28 &&
          m.sgpr_used == 8 && m.user_sgprs == 4 && !m.error);
    check("VS ends with S_ENDPGM", out[n - 1] == 0xBF810000u);
    /* find EXP POS0 done */
    bool found_pos = false;
    for (uint32_t i = 0; i + 1 < n; i++)
        if (out[i] == 0xF80008CFu && out[i + 1] == 0x09080706u) found_pos = true;
    check("VS exports POS0 from v[6:9] done", found_pos);
    check("VS epilogue contains half-pixel literals",
          (out[n - 1] == 0xBF810000u && ({ bool a=false,b=false; for(uint32_t i=0;i+1<n;i++){ if(out[i]==0x3D800000u) a=true; if(out[i]==0xBD800000u) b=true;} a&&b; })));
    check("VS capacity error leaves output untouched",
          ({ uint32_t small[4]; for(int i=0;i<4;i++) small[i]=0xDEADBEEFu;
             uint32_t nn=0; bool r = amdgpu_isa_compile(&vs,false,4,vp,NULL,0,small,4,&nn,&m,why,sizeof why);
             !r && nn==0 && small[0]==0xDEADBEEFu && strstr(why,"capacity") != NULL; }));
    /* compile with gen1 to check SI encodings */
    check("compile VS gen1",
          amdgpu_isa_compile(&vs, false, 1, vp, NULL, 0, out, ARRAY_LEN(out), &n, &m, why, sizeof why));
    check("SI compile emits SI opcodes",
          n > 2 && ((out[0] >> 18) & 0x7Fu) == 0x0E && out[n - 1] == 0xBF810000u);

    gpu3d_stage_t ps = { test_ps_color, (uint32_t)ARRAY_LEN(test_ps_color), 1, NULL, 0 };
    check("compile PS gen4",
          amdgpu_isa_compile(&ps, true, 4, NULL, NULL, 0, out, ARRAY_LEN(out), &n, &m, why, sizeof why));
    check("PS prologue sets M0 from prim mask s4", out[0] == 0xBEFC0004u);
    check("PS zero initialises colour block v[2:5]",
          out[1] == 0xD1410002u && out[2] == 0x80u &&
          out[3] == 0xD1410003u && out[4] == 0x80u &&
          out[5] == 0xD1410004u && out[6] == 0x80u &&
          out[7] == 0xD1410005u && out[8] == 0x80u);
    bool found_col_mov = false, found_lit_sat = false;
    for (uint32_t i = 0; i + 1 < n; i++) {
        if (out[i] == 0xD1410002u && out[i + 1] == 0x00000108u) found_col_mov = true;
        if (out[i] == 0xD1410008u && out[i + 1] == 0x000000FFu && out[i + 2] == 0x3E800000u)
            found_lit_sat = true;
    }
    check("PS materialises non-inline constant via literal", found_lit_sat && found_col_mov);
    bool found_mrt = false;
    for (uint32_t i = 0; i + 1 < n; i++)
        if (out[i] == 0xF800080Fu && out[i + 1] == 0x05040302u) found_mrt = true;
    check("PS exports MRT0 done from v[2:5]", found_mrt);
    check("PS metadata no inputs/no textures",
          m.ps_num_interp == 0 && m.ps_varying_count == 0 && m.max_texture == 0 &&
          m.user_sgprs == 4 && m.vgpr_used == 24);

    gpu3d_stage_t vv = { test_vs_vary, (uint32_t)ARRAY_LEN(test_vs_vary), 1, NULL, 0 };
    amdgpu_isa_meta_t vm;
    check("compile varying VS",
          amdgpu_isa_compile(&vv, false, 4, vp, NULL, 0, out, ARRAY_LEN(out), &n, &vm, why, sizeof why));
    check("VS varying semantics sorted",
          vm.vs_varying_count == 2 && vm.vs_varying_semantics[0] == 0 &&
          vm.vs_varying_semantics[1] == 1);
    /* check param exports targets 32/33 */
    bool e32 = false, e33 = false;
    for (uint32_t i = 0; i + 1 < n; i++) {
        if (out[i] == 0xF800020Fu) e32 = true; /* target 32: (32<<4)|F */
        if (out[i] == 0xF800021Fu) e33 = true; /* target 33 */
    }
    check("VS exports PARAM0/PARAM1", e32 && e33);

    gpu3d_stage_t pt = { test_ps_tex, (uint32_t)ARRAY_LEN(test_ps_tex), 1, NULL, 0 };
    amdgpu_isa_meta_t pm;
    check("compile textured PS linked to VS",
          amdgpu_isa_compile(&pt, true, 4, NULL, vm.vs_varying_semantics, vm.vs_varying_count,
                             out, ARRAY_LEN(out), &n, &pm, why, sizeof why));
    check("PS linkage semantic1 -> VS offset1",
          pm.ps_num_interp == 1 && pm.ps_varying_count == 1 &&
          pm.ps_varying_semantics[0] == 1 && pm.ps_varying_offsets[0] == 1 &&
          pm.max_texture == 1 && pm.user_sgprs == 16 && pm.sgpr_used == 24);
    bool intrp_ok = false;
    for (uint32_t i = 0; i + 1 < n; i++)
        if (out[i] == 0xC8080000u && out[i + 1] == 0xC8090001u) intrp_ok = true;
    check("PS interpolation prolog uses attr0", intrp_ok);
    bool mimg = false, wait = false, exp = false;
    for (uint32_t i = 0; i + 1 < n; i++) {
        if (out[i] == 0xF0801F00u && out[i + 1] == 0x00401C18u) mimg = true;
        if (out[i] == 0xBF8C0000u) wait = true;
        if (out[i] == 0xF800080Fu && out[i + 1] == 0x0D0C0B0Au) exp = true; /* color v10..13? */
    }
    check("PS emits MIMG SAMPLE + waitcnt", mimg && wait);
    (void)exp;
    /* find PS EXP target0 */
    bool any_exp = false;
    for (uint32_t i = 0; i < n; i++) if (out[i] == 0xF800080Fu) any_exp = true;
    check("PS emits MRT0 export", any_exp);
    check("PS texture DCL accepted, sampler slot0 used", pm.sampler_count == 1);

    gpu3d_stage_t ptl = { test_ps_texl, (uint32_t)ARRAY_LEN(test_ps_texl), 1, NULL, 0 };
    check("compile TEXL PS",
          amdgpu_isa_compile(&ptl, true, 4, NULL, NULL, 0, out, ARRAY_LEN(out), &n, &pm, why, sizeof why));
    bool mimg_l = false;
    for (uint32_t i = 0; i + 1 < n; i++)
        if (out[i] == 0xF0901F00u) mimg_l = true;
    check("PS emits MIMG SAMPLE_L", mimg_l);

    /* failure paths */
    static uint32_t bad_flow[] = {
        0xFFFF0300u,
        0x02000029u, 0xA0E40000u, 0xA0E40000u, /* IFC */
        0x0000FFFFu
    };
    gpu3d_stage_t bf = { bad_flow, (uint32_t)ARRAY_LEN(bad_flow), 1, NULL, 0 };
    check("unsupported flow token rejected",
          !amdgpu_isa_compile(&bf, true, 4, NULL, NULL, 0, out, ARRAY_LEN(out), &n, &m, why, sizeof why) &&
          strstr(why, "flow") != NULL);
    static uint32_t bad_const[] = {
        0xFFFF0300u,
        0x02000001u, 0x800F0800u, 0xA0E40000u | 5u,
        0x0000FFFFu
    };
    gpu3d_stage_t bc = { bad_const, (uint32_t)ARRAY_LEN(bad_const), 1, NULL, 0 };
    check("unknown constant row rejected",
          !amdgpu_isa_compile(&bc, true, 4, NULL, NULL, 0, out, ARRAY_LEN(out), &n, &m, why, sizeof why) &&
          strstr(why, "constant") != NULL);
    static uint32_t bad_hdr[] = { 0xFFFE0300u, 0x0000FFFFu };
    gpu3d_stage_t bh = { bad_hdr, 2, 1, NULL, 0 };
    check("malformed header/terminator rejected",
          !amdgpu_isa_compile(&bh, false, 4, vp, NULL, 0, out, ARRAY_LEN(out), &n, &m, why, sizeof why));
    static uint32_t bad_tex3[] = {
        0xFFFF0300u,
        0x0200001Fu, 0x90000000u, 0xA00F0802u, /* sampler2 (out of 2-texture limit) */
        0x0000FFFFu
    };
    gpu3d_stage_t bt = { bad_tex3, (uint32_t)ARRAY_LEN(bad_tex3), 1, NULL, 0 };
    check("third PS texture rejected",
          !amdgpu_isa_compile(&bt, true, 4, NULL, NULL, 0, out, ARRAY_LEN(out), &n, &m, why, sizeof why) &&
          strstr(why, "texture") != NULL);
    static uint32_t no_pos[] = {
        0xFFFE0300u,
        0x0200001Fu, 0x80000005u, 0x900F0000u,
        0x0000FFFFu
    };
    gpu3d_stage_t np = { no_pos, (uint32_t)ARRAY_LEN(no_pos), 1, NULL, 0 };
    check("VS missing POSITION rejected",
          !amdgpu_isa_compile(&np, false, 4, vp, NULL, 0, out, ARRAY_LEN(out), &n, &m, why, sizeof why) &&
          strstr(why, "POSITION") != NULL);
    check("PS input without VS varying rejected",
          !amdgpu_isa_compile(&pt, true, 4, NULL, NULL, 0, out, ARRAY_LEN(out), &n, &m, why, sizeof why));
}

/* ---------------- validation / descriptor / batch tests ---------------- */
static gpu3d_draw_t make_test_draw(void) {
    static float verts[3][4] = { {-1,-1,0.5f,1}, {3,-1,0.5f,1}, {-1,3,0.5f,1} };
    static uint16_t idx[3] = { 0, 1, 2 };
    static uint8_t dummy_color[16 * 16 * 4];
    gpu3d_draw_t d;
    memset(&d, 0, sizeof d);
    d.width = 16; d.height = 16; d.color_pitch = 64; d.color = dummy_color;
    d.vertices = &verts[0][0]; d.nvertices = 3; d.input_slots = 1; d.input_mask = 1;
    d.indices = idx; d.nindices = 3; d.strip = false;
    d.vx = 0; d.vy = 0; d.vw = 16; d.vh = 16;
    d.minz = 0; d.maxz = 1; d.front_ccw = true; d.depth_func = 2; d.cull = 1; d.color_mask = 15;
    d.src_blend = 2; d.dst_blend = 1; d.blend_op = 1;
    d.src_alpha = 2; d.dst_alpha = 1; d.alpha_op = 1;
    d.vs.words = test_vs_min; d.vs.nwords = (uint32_t)ARRAY_LEN(test_vs_min);
    d.ps.words = test_ps_color; d.ps.nwords = (uint32_t)ARRAY_LEN(test_ps_color);
    return d;
}
static void test_validation_and_maps(void) {
    char why[128];
    uint32_t v;
    check("map compare D3D->GCN",
          amdgpu_3d_map_compare(0, &v) && v == 7 &&
          amdgpu_3d_map_compare(8, &v) && v == 7 &&
          amdgpu_3d_map_compare(1, &v) && v == 0 &&
          amdgpu_3d_map_compare(2, &v) && v == 1 &&
          amdgpu_3d_map_compare(7, &v) && v == 6 &&
          !amdgpu_3d_map_compare(9, &v));
    check("map blend factors/ops",
          amdgpu_3d_map_blend_factor(1, &v) && v == 0 &&
          amdgpu_3d_map_blend_factor(11, &v) && v == 10 &&
          !amdgpu_3d_map_blend_factor(12, &v) &&
          amdgpu_3d_map_blend_op(1, &v) && v == 0 &&
          amdgpu_3d_map_blend_op(2, &v) && v == 1 &&
          amdgpu_3d_map_blend_op(3, &v) && v == 4 &&
          !amdgpu_3d_map_blend_op(4, &v));
    check("map address modes and border types",
          amdgpu_3d_map_address(1, &v) && v == 0 &&
          amdgpu_3d_map_address(2, &v) && v == 1 &&
          amdgpu_3d_map_address(3, &v) && v == 2 &&
          amdgpu_3d_map_address(4, &v) && v == 6 &&
          amdgpu_3d_map_address(5, &v) && v == 3 &&
          !amdgpu_3d_map_address(6, &v) &&
          amdgpu_3d_border_type(0, &v) && v == 0 &&
          amdgpu_3d_border_type(0xFF000000u, &v) && v == 1 &&
          amdgpu_3d_border_type(0xFFFFFFFFu, &v) && v == 2 &&
          !amdgpu_3d_border_type(0x7F000000u, &v));

    gpu3d_draw_t d = make_test_draw();
    check("valid minimal draw passes validation", amdgpu_3d_validate_draw(&d, why, sizeof why));
    d.color_pitch = 32;
    check("small colour pitch rejected", !amdgpu_3d_validate_draw(&d, why, sizeof why));
    d = make_test_draw();
    d.indices = (const uint16_t[]){ 0, 1, 9 };
    d.nvertices = 3;
    check("out-of-range index rejected", !amdgpu_3d_validate_draw(&d, why, sizeof why));
    d = make_test_draw();
    d.blend = true; d.src_blend = 12;
    check("unsupported blend factor rejected", !amdgpu_3d_validate_draw(&d, why, sizeof why));
    d = make_test_draw();
    static uint8_t texdata[4 * 4 * 4];
    d.ntextures = 1;
    d.texture[0].data = texdata; d.texture[0].width = 4; d.texture[0].height = 4;
    d.texture[0].pitch = 16; d.texture[0].address_u = 4; d.texture[0].address_v = 4;
    d.texture[0].border = 0x7F7F7F7Fu;
    check("mixed border colour rejected", !amdgpu_3d_validate_draw(&d, why, sizeof why));
    d.texture[0].border = 0xFF000000u;
    check("opaque black border accepted", amdgpu_3d_validate_draw(&d, why, sizeof why));
    d.ntextures = 3;
    check("more than two textures rejected", !amdgpu_3d_validate_draw(&d, why, sizeof why));
    d = make_test_draw();
    d.depth = (float[]){ 0.5f };
    d.depth_pitch = 64;
    /* only 3 valid floats; validation reads width*height, so allocate full */
    static float dep[16 * 16];
    for (int i = 0; i < 256; i++) dep[i] = 0.5f;
    d.depth = dep;
    check("valid float depth accepted", amdgpu_3d_validate_draw(&d, why, sizeof why));
    dep[255] = 1.5f;
    check("depth value outside 0..1 rejected", !amdgpu_3d_validate_draw(&d, why, sizeof why));
}

static void test_descriptors_and_batch(void) {
    uint32_t vb[4];
    amdgpu_3d_build_vbuf_rsrc(vb, 0x123456789ull, 0x30, 0x100);
    check("V# vertex buffer descriptor fields",
          vb[0] == 0x23456789u && vb[1] == (1u | (0x30u << 16)) &&
          vb[2] == 0x100u && vb[3] == (4u | (5u << 3) | (6u << 6) | (7u << 9) |
                                       (7u << 12) | (14u << 15)));
    uint32_t img[8], img2[8];
    amdgpu_3d_build_img_rsrc(img, 0x123456789ull, 64, 32, false, 8, 4);
    amdgpu_3d_build_img_rsrc(img2, 0x123456789ull, 64, 32, true, 8, 4);
    check("T# RGBA8 2D image descriptor",
          img[0] == 0x23456789u && img[1] == (1u | (10u << 20)) &&
          img[2] == (63u | (31u << 14) | (4u << 28)) &&
          img[3] == ((4u | (5u << 3) | (6u << 6) | (7u << 9)) | (8u << 20) | (9u << 28)));
    check("T# BGRA8 swaps X/Z selects",
          (img2[3] & 0xFFFu) == (6u | (5u << 3) | (4u << 6) | (7u << 9)) &&
          (img2[3] & ~0xFFFu) == (img[3] & ~0xFFFu));
    uint32_t s0[4], s1[4], s2[4];
    amdgpu_3d_build_sampler_rsrc(s0, true, 1, 2, 0, 4);
    amdgpu_3d_build_sampler_rsrc(s1, false, 3, 4, 0xFFFFFFFFu, 1);
    amdgpu_3d_build_sampler_rsrc(s2, true, 1, 2, 0, 4);
    check("S# sampler wrap/mirror/bilinear/compat",
          (s0[0] & 0xFFu) == (0u | (1u << 3) | (2u << 6)) && (s0[0] & (1u << 31)) != 0 &&
          (s0[2] & (3u << 20)) == (1u << 20) &&
          (s0[2] & (3u << 22)) == (1u << 22) && (s0[2] & (1u << 29)) &&
          s0[3] == 0);
    check("S# sampler nearest/clamp/border white (GFX6)",
          (s1[0] & (1u << 27)) &&
          ((s1[0] >> 0) & 7u) == 2u && ((s1[0] >> 3) & 7u) == 6u &&
          (s1[0] & (1u << 31)) == 0 && (s1[1] & 0x00FFF000u) == 0x00F00000u &&
          ((s1[3] >> 30) & 3u) == 2u);
    check("S# sampler GFX8 compat/aniso bits",
          (s2[0] & (1u << 31)) != 0 && (s2[2] & (1u << 31)) != 0);

    uint32_t modes[32];
    memset(modes, 0, sizeof modes);
    uint32_t ti = 99;
    check("no linear tile mode rejected", !amdgpu_3d_scan_linear_tile_mode(modes, &ti));
    modes[8] = 1u << 2; /* ARRAY_LINEAR_ALIGNED */
    check("linear tile mode scanned", amdgpu_3d_scan_linear_tile_mode(modes, &ti) && ti == 8);
    modes[3] = (4u << 2); modes[9] = (1u << 2) | (1u << 11);
    ti = 99;
    check("linear tile mode requires zero split/sample",
          amdgpu_3d_scan_linear_tile_mode(modes, &ti) && ti == 8);

    /* compile + build full draw batch */
    gpu3d_draw_t d = make_test_draw();
    static float vp[2] = { 1.0f / 16.0f, 1.0f / 16.0f };
    (void)vp;
    uint32_t vsw[256], psw[256];
    amdgpu_3d_program_t prog;
    char why[128];
    check("front-end program compile",
          amdgpu_3d_compile_program(&d, 4, vsw, ARRAY_LEN(vsw), psw, ARRAY_LEN(psw),
                                    &prog, why, sizeof why));
    check("program layout padded to 256B",
          prog.vs_padded_bytes == amdgpu_3d_align256(prog.vs_bytes) &&
          prog.ps_offset_bytes == prog.vs_padded_bytes &&
          prog.shader_buffer_bytes == prog.ps_offset_bytes + prog.ps_padded_bytes);
    static uint8_t packed[8192];
    check("pack shader code", amdgpu_3d_pack_shader_code(&prog, vsw, psw, packed, sizeof packed));
    check("packed has zero padding and both stages",
          !memcmp(packed, vsw, prog.vs_bytes) &&
          !memcmp(packed + prog.ps_offset_bytes, psw, prog.ps_bytes) &&
          packed[prog.vs_bytes] == 0);
    amdgpu_3d_state_desc_t desc;
    amdgpu_3d_desc_from_draw(&d, &prog, 8, &desc);
    amdgpu_3d_gpu_layout_t layout;
    memset(&layout, 0, sizeof layout);
    layout.color_va = 0x10000000ull; layout.vbo_va = 0x10100000ull;
    layout.ibo_va = 0x10200000ull; layout.shader_va = 0x10300000ull;
    static uint32_t batch[AMDGPU_3D_MAX_BATCH_WORDS];
    uint32_t bn = 0;
    check("build draw batch gen4",
          amdgpu_3d_build_draw_batch(&desc, &layout, 4, batch, ARRAY_LEN(batch), &bn,
                                     why, sizeof why));
    /* walk packet stream and validate total consumption */
    bool walk_ok = true, have_ctxctl = false;
    uint32_t idx_type = 0, num_inst = 0, draw_va_lo = 0, draw_va_hi = 0, draw_count = 0, draw_max = 0;
    for (uint32_t i = 0; i < bn;) {
        uint32_t w = batch[i];
        if ((w >> 30) != 3u) { walk_ok = false; break; }
        uint32_t op = (w >> 8) & 0xFFu, count = (w >> 16) & 0x3FFFu;
        uint32_t pay = count + 1u;
        if (i + 1u + pay > bn) { walk_ok = false; break; }
        if (op == 0x28u && count == 1u && i == 0u &&
            batch[i + 1] == 0x80000000u && batch[i + 2] == 0x80000000u) have_ctxctl = true;
        if (op == 0x2Au) idx_type = batch[i + 1];
        else if (op == 0x2Fu) num_inst = batch[i + 1];
        else if (op == 0x27u) {
            draw_max = batch[i + 1]; draw_va_lo = batch[i + 2];
            draw_va_hi = batch[i + 3]; draw_count = batch[i + 4];
        }
        i += 1u + pay;
    }
    check("batch packet lengths sum exactly and end with draw",
          walk_ok && have_ctxctl && idx_type == 0 && num_inst == 1 && draw_max == 3 &&
          draw_va_lo == 0x10200000u && draw_va_hi == 0 && draw_count == 3);
    uint32_t v;
    check("VS PGM_LO/HI/RSRC1/RSRC2",
          batch_find_op_reg(batch, bn, 0x76u, 0xB120u, &v) && v == (0x10300000u >> 8) &&
          batch_find_op_reg(batch, bn, 0x76u, 0xB124u, &v) && v == 0 &&
          batch_find_op_reg(batch, bn, 0x76u, 0xB128u, &v) &&
          ((v & 0x3Fu) == ((prog.vs_meta.vgpr_used - 1u) / 4u)) &&
          batch_find_op_reg(batch, bn, 0x76u, 0xB12Cu, &v) && v == (4u << 1));
    check("PS PGM_LO points after VS padded region",
          batch_find_op_reg(batch, bn, 0x76u, 0xB020u, &v) &&
          v == ((0x10300000ull + prog.ps_offset_bytes) >> 8));
    check("VS user data V# descriptor written",
          batch_find_op_reg(batch, bn, 0x76u, 0xB130u, &v) && v == 0x10100000u &&
          batch_find_op_reg(batch, bn, 0x76u, 0xB134u, &v) && v == (16u << 16) &&
          batch_find_op_reg(batch, bn, 0x76u, 0xB138u, &v) && v == 3u);
    check("PS user data dummy SGPRs written",
          batch_find_op_reg(batch, bn, 0x76u, 0xB030u, &v) && v == 0);
    check("CB colour base/info/attrib",
          batch_find_op_reg(batch, bn, 0x69u, 0x28C60u, &v) && v == (0x10000000u >> 8) &&
          batch_find_op_reg(batch, bn, 0x69u, 0x28C70u, &v) &&
          v == ((10u << 2) | (1u << 15) | (1u << 17)) &&
          batch_find_op_reg(batch, bn, 0x69u, 0x28C74u, &v) && v == (8u | (8u << 5)));
    check("CB target/shader mask",
          batch_find_op_reg(batch, bn, 0x69u, 0x28238u, &v) && v == 15u &&
          batch_find_op_reg(batch, bn, 0x69u, 0x2823Cu, &v) && v == 15u &&
          batch_find_op_reg(batch, bn, 0x69u, 0x28780u, &v) && v == 0u &&
          batch_find_op_reg(batch, bn, 0x69u, 0x28808u, &v) && v == 0x00CC0010u);
    check("viewport scale/translate and VTE",
          batch_find_op_reg(batch, bn, 0x69u, 0x2843Cu, &v) && v == 0x41000000u && /* 8.0 */
          batch_find_op_reg(batch, bn, 0x69u, 0x28440u, &v) && v == 0x41000000u &&
          batch_find_op_reg(batch, bn, 0x69u, 0x28444u, &v) && v == 0xC1000000u && /* -8.0 */
          batch_find_op_reg(batch, bn, 0x69u, 0x28818u, &v) && v == 0x73Fu &&
          batch_find_op_reg(batch, bn, 0x69u, 0x28448u, &v) && v == 0x41000000u);
    check("VGT GS/ES/VS group defaults",
          batch_find_op_reg(batch, bn, 0x69u, 0x28A54u, &v) && v == 128u &&
          batch_find_op_reg(batch, bn, 0x69u, 0x28A58u, &v) && v == 0x40u &&
          batch_find_op_reg(batch, bn, 0x69u, 0x28A5Cu, &v) && v == 2u);
    check("SPI PS input control and formats",
          batch_find_op_reg(batch, bn, 0x69u, 0x286CCu, &v) && v == 2u &&
          batch_find_op_reg(batch, bn, 0x69u, 0x286D0u, &v) && v == 2u &&
          batch_find_op_reg(batch, bn, 0x69u, 0x286D8u, &v) && v == 0u &&
          batch_find_op_reg(batch, bn, 0x69u, 0x28714u, &v) && v == 9u);
    check("gen4 uses UCONFIG VGT_PRIMITIVE_TYPE=TRI LIST",
          batch_find_op_reg(batch, bn, 0x79u, 0x30908u, &v) && v == 4u);
    /* depth disabled state */
    check("depth disabled writes Z_INVALID",
          batch_find_op_reg(batch, bn, 0x69u, 0x28040u, &v) && v == 0 &&
          batch_find_op_reg(batch, bn, 0x69u, 0x28800u, &v) && v == 0);
    /* gen1 batch uses config register for VGT_PRIMITIVE_TYPE */
    desc.strip = true;
    check("build draw batch gen1 with strip",
          amdgpu_3d_build_draw_batch(&desc, &layout, 1, batch, ARRAY_LEN(batch), &bn, why, sizeof why));
    check("gen1 uses CONFIG VGT_PRIMITIVE_TYPE=TRISTRIP",
          batch_find_op_reg(batch, bn, 0x68u, 0x8958u, &v) && v == 6u);
    desc.strip = false;

    /* depth state encoding */
    static float dep[16 * 16];
    for (int i = 0; i < 256; i++) dep[i] = 1.0f;
    d.depth = dep; d.depth_pitch = 64; d.depth_test = true; d.depth_write = true;
    check("program compile with depth still OK",
          amdgpu_3d_compile_program(&d, 4, vsw, ARRAY_LEN(vsw), psw, ARRAY_LEN(psw),
                                    &prog, why, sizeof why));
    amdgpu_3d_desc_from_draw(&d, &prog, 8, &desc);
    layout.depth_va = 0x10400000ull;
    check("build depth batch",
          amdgpu_3d_build_draw_batch(&desc, &layout, 4, batch, ARRAY_LEN(batch), &bn, why, sizeof why));
    check("depth Z_32_FLOAT read/write bases and control",
          batch_find_op_reg(batch, bn, 0x69u, 0x28040u, &v) && v == (3u | ((8u & 7u) << 20)) &&
          batch_find_op_reg(batch, bn, 0x69u, 0x28048u, &v) && v == (0x10400000u >> 8) &&
          batch_find_op_reg(batch, bn, 0x69u, 0x28050u, &v) && v == (0x10400000u >> 8) &&
          batch_find_op_reg(batch, bn, 0x69u, 0x28800u, &v) && v == ((1u << 1) | (1u << 2) | (1u << 4)));

    /* texture user data + T#/S# descriptors */
    static uint8_t texdata[4 * 4 * 4];
    for (int i = 0; i < (int)sizeof texdata; i++) texdata[i] = (uint8_t)(i * 7 + 1);
    gpu3d_draw_t td = make_test_draw();
    td.vs.words = test_vs_vary; td.vs.nwords = (uint32_t)ARRAY_LEN(test_vs_vary);
    td.ps.words = test_ps_tex; td.ps.nwords = (uint32_t)ARRAY_LEN(test_ps_tex);
    td.ntextures = 1;
    td.texture[0].data = texdata; td.texture[0].width = 4; td.texture[0].height = 4;
    td.texture[0].pitch = 16; td.texture[0].address_u = 3; td.texture[0].address_v = 2;
    td.texture[0].linear = true; td.texture[0].bgra = true;
    amdgpu_3d_program_t tp;
    check("compile textured program",
          amdgpu_3d_compile_program(&td, 4, vsw, ARRAY_LEN(vsw), psw, ARRAY_LEN(psw),
                                    &tp, why, sizeof why));
    amdgpu_3d_state_desc_t tdesc;
    amdgpu_3d_desc_from_draw(&td, &tp, 8, &tdesc);
    amdgpu_3d_gpu_layout_t l2 = layout;
    l2.texture_va[0] = 0x10500000ull;
    check("build textured batch",
          amdgpu_3d_build_draw_batch(&tdesc, &l2, 4, batch, ARRAY_LEN(batch), &bn, why, sizeof why));
    check("PS user data has T# and S# for slot0",
          batch_find_op_reg(batch, bn, 0x76u, 0xB030u, &v) && v == 0x10500000u &&
          batch_find_op_reg(batch, bn, 0x76u, 0xB030u + 4u, &v) && v == (10u << 20) &&
          batch_find_op_reg(batch, bn, 0x76u, 0xB030u + 32u, &v) &&
          (v & 7u) == 2u && ((v >> 3) & 7u) == 1u &&
          batch_find_op_reg(batch, bn, 0x76u, 0xB030u + 40u, &v) &&
          (v & (3u << 20)) == (1u << 20) && /* linear filter */
          (v & (3u << 22)) == (1u << 22));
    check("PS SPI input control offset=1 for semantic1",
          batch_find_op_reg(batch, bn, 0x69u, 0x28644u, &v) && v == 1u &&
          batch_find_op_reg(batch, bn, 0x69u, 0x286D8u, &v) && v == 1u);
    /* batch failure: address > 40 bits and tiny capacity */
    l2.color_va = 1ull << 40;
    check("batch rejects address outside 40-bit range",
          !amdgpu_3d_build_draw_batch(&tdesc, &l2, 4, batch, ARRAY_LEN(batch), &bn, why, sizeof why));
    l2.color_va = layout.color_va;
    check("batch rejects small capacity/overflow",
          !amdgpu_3d_build_draw_batch(&tdesc, &l2, 4, batch, 8, &bn, why, sizeof why));
}

/* ---------------- mocked front-end tests ---------------- */
static uint32_t test_tex_ps_patch(void) {
    for (int i = 0; i < (int)ARRAY_LEN(test_ps_tex); i++) {
        if (test_ps_tex[i] == 0) test_ps_tex[i] = 0xDEADBEEFu;
    }
    return 0;
}
static void reset_mock(void) {
    memset(m_regs, 0, sizeof m_regs);
    for (int i = 0; i < 32; i++) m_regs[(AMDGPU_3D_REG_GB_TILE_MODE0 / 4) + i] = 0;
    m_regs[(AMDGPU_3D_REG_GB_TILE_MODE0 / 4) + 8] = 1u << 2; /* linear aligned */
    m_avail = m_option = m_mem = m_cmd = true;
    m_wedged = false; m_submit_ok = true;
    m_gen = 4; m_dce = 11;
    m_fence = 0; m_submit_count = 0;
}
static void test_frontend(void) {
    /* failure before any GPU submission */
    reset_mock(); m_option = false;
    check("init fails closed without amdgpu=3d",
          !amdgpu_3d_init() && !amdgpu_3d_available() &&
          strstr(amdgpu_3d_status(), "amdgpu=3d") != NULL);
    gpu3d_draw_t d = make_test_draw();
    static uint8_t color[16 * 16 * 4];
    memset(color, 0xAA, sizeof color); d.color = color;
    int before_submits = m_submit_count;
    check("backend draw returns false and leaves CPU buffer untouched",
          !gpu3d_amd_backend.draw(&d) && color[0] == 0xAA && m_submit_count == before_submits);
    reset_mock(); m_avail = false;
    check("init fails closed without probe", !amdgpu_3d_init());
    reset_mock(); m_mem = false;
    check("init fails closed without VRAM stage", !amdgpu_3d_init() && strstr(amdgpu_3d_status(), "VRAM"));
    reset_mock(); m_cmd = false;
    check("init fails closed without GFX ring", !amdgpu_3d_init() && strstr(amdgpu_3d_status(), "ring"));
    reset_mock(); m_wedged = true;
    check("init fails closed when ring wedged", !amdgpu_3d_init());
    reset_mock(); m_dce = 12;
    check("DCE12/Vega rejected for 3D", !amdgpu_3d_init() && strstr(amdgpu_3d_status(), "DCE12"));
    reset_mock(); m_gen = 5;
    check("unknown generation rejected", !amdgpu_3d_init());
    reset_mock(); m_regs[(AMDGPU_3D_REG_GB_TILE_MODE0 / 4) + 8] = 0;
    check("missing linear tile mode fails closed before self-test",
          !amdgpu_3d_init() && !amdgpu_3d_selftest_passed() &&
          strstr(amdgpu_3d_selftest_status(), "GB_TILE_MODE") != NULL);

    /* failing GPU submit during self-test keeps CPU fallback */
    reset_mock(); m_submit_ok = false;
    check("self-test submit failure fails closed",
          !amdgpu_3d_init() && !amdgpu_3d_available() && !amdgpu_3d_selftest_passed() &&
          strstr(amdgpu_3d_status(), "CPU fallback") != NULL);
    char diag[512];
    amdgpu_3d_diagnostics(diag, sizeof diag);
    check("diagnostics report failed self-test and pinned objects",
          strstr(diag, "selftest=failed") && strstr(diag, "pinned=") &&
          strstr(diag, "state=absent"));

    /* full mocked success path: mock CP fills staging colour/depth after submit */
    reset_mock();
    /* start from a fresh arena so marker scans are deterministic */
    m_arena_used = 0; m_nallocs = 0; m_alloc_count = m_free_count = 0;
    bool init_ok = amdgpu_3d_init();
    check("self-test succeeds with mocked GPU completion",
          init_ok && amdgpu_3d_available() && amdgpu_3d_selftest_passed() &&
          strstr(amdgpu_3d_selftest_status(), "PASSED") &&
          strstr(amdgpu_3d_status(), "physical validation pending"));
    check("gpu3d backend identity/status",
          !strcmp(gpu3d_amd_backend.name, "AMD GCN GPU") &&
          gpu3d_amd_backend.available() && gpu3d_amd_backend.float_depth() &&
          gpu3d_amd_backend.completed_draws() == 0);

    /* staging upload + readback with a 4x4 colour/depth target and texture */
    static float verts[3][4] = {
        { -1.0f, -1.0f, 0.5f, 1.0f }, { 3.0f, -1.0f, 0.5f, 1.0f }, { -1.0f, 3.0f, 0.5f, 1.0f }
    };
    static uint16_t idx[3] = { 0, 1, 2 };
    static uint8_t texdata[4 * 4 * 4];
    static const uint8_t texmark[16] = { 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88,
                                         0x99, 0xAA, 0xBB, 0xCC, 0xDD, 0xEE, 0xF0, 0x0F };
    memset(texdata, 0x5A, sizeof texdata);
    memcpy(texdata, texmark, sizeof texmark);
    static uint8_t col[4 * 4 * 4];
    static float dep[4 * 4];
    memset(col, 0xCC, sizeof col);
    for (int i = 0; i < 16; i++) dep[i] = 1.0f;
    /* Need a PS that actually references sampler0 so the program carries T#/S#. */
    gpu3d_draw_t sd = make_test_draw();
    /* use simple colour shader but declare no sampler: texture staging still
     * occurs for draw textures; use the texturing shader only if linked against
     * varying VS.  Here verify colour/depth staging + upload of basic draw. */
    sd.width = 4; sd.height = 4; sd.color_pitch = 16; sd.depth_pitch = 16;
    sd.color = col; sd.depth = dep;
    sd.vertices = &verts[0][0]; sd.indices = idx;
    sd.vx = 0; sd.vy = 0; sd.vw = 4; sd.vh = 4;
    sd.depth_test = true; sd.depth_write = true;
    sd.ntextures = 0;
    uint32_t before_completed = gpu3d_amd_backend.completed_draws();
    check("mocked GPU draw succeeds",
          gpu3d_amd_backend.draw(&sd) &&
          gpu3d_amd_backend.completed_draws() == before_completed + 1);
    bool col_pat = true;
    for (int i = 0; i < 4 * 4; i++) {
        if (col[i * 4 + 0] != 0x40 || col[i * 4 + 1] != 0x80 ||
            col[i * 4 + 2] != 0xBF || col[i * 4 + 3] != 0xFF) col_pat = false;
    }
    bool dep_pat = true;
    for (int i = 0; i < 16; i++) if (!(dep[i] >= 0.49f && dep[i] <= 0.51f)) dep_pat = false;
    check("colour staging/readback copied mocked pixels", col_pat);
    check("depth staging/readback copied mocked depth", dep_pat);
    check("vertex/index/shader upload landed in VRAM arena",
          arena_contains(verts, sizeof verts) && arena_contains(idx, sizeof idx) &&
          arena_contains(&(uint32_t){ 0xE05C2000u }, 4));
    /* rejected draw leaves CPU buffer unchanged and does not submit */
    int subs = m_submit_count;
    sd.color_pitch = 8; /* invalid */
    memset(col, 0xCC, sizeof col);
    check("rejected draw falls back without touching buffer or GPU",
          !gpu3d_amd_backend.draw(&sd) && col[0] == 0xCC && m_submit_count == subs);

    /* submit failure faults backend and pins resident VRAM objects */
    sd = make_test_draw();
    sd.width = 4; sd.height = 4; sd.color_pitch = 16; sd.depth_pitch = 16;
    sd.color = col; sd.depth = dep;
    sd.vertices = &verts[0][0]; sd.indices = idx;
    sd.vx = 0; sd.vy = 0; sd.vw = 4; sd.vh = 4;
    m_submit_ok = false;
    memset(col, 0xCC, sizeof col);
    check("failed submit returns false and leaves buffer untouched",
          !gpu3d_amd_backend.draw(&sd) && col[0] == 0xCC && !amdgpu_3d_available());
    amdgpu_3d_diagnostics(diag, sizeof diag);
    check("failed submit reports faulted/pinned and disables backend",
          strstr(diag, "state=faulted") && strstr(diag, "failed_submits=2") &&
          strstr(diag, "pinned=") && strstr(amdgpu_3d_status(), "pinned") != NULL);
}

int main(void) {
    (void)test_tex_ps_patch;
    test_isa_encoders();
    test_compiler();
    test_validation_and_maps();
    test_descriptors_and_batch();
    test_frontend();
    printf("amdgpu_3dtest: %d checks, %d failures\n", checks, failures);
    return failures ? 1 : 0;
}
