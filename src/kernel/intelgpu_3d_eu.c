/* Gen9 EU machine-code encoder and minimal legacy SM3 subset compiler.
 * Hardware opcodes follow Mesa's pre-Xe table / Gen9 PRM (MOV=1, ADD=64,
 * MUL=65, MATH=56, FRC=67, DP3=86, DP4=84, PLN=90, MAD=91, NOP=126, SEND=49).
 *
 * This file is deliberately self-contained and host-testable: the encoder is
 * pure bit packing and the compiler only needs memcpy/memset/snprintf.  It is
 * freestanding-C compatible for the kernel build as well.  See the conventions
 * documented in intelgpu_3d_eu.h. */
#include "kernel.h"
#include "intelgpu_3d_eu.h"

/* ---------------- SM3 token conventions ---------------- */
enum {
    SMR_TEMP = 0, SMR_INPUT = 1, SMR_CONST = 2, SMR_OUTPUT = 6,
    SMR_COLOR = 8, SMR_SAMPLER = 10
};
enum {
    SMO_MOV = 1, SMO_ADD = 2, SMO_SUB = 3, SMO_MAD = 4, SMO_MUL = 5,
    SMO_RCP = 6, SMO_RSQ = 7, SMO_DP3 = 8, SMO_DP4 = 9, SMO_MIN = 10,
    SMO_MAX = 11, SMO_SLT = 12, SMO_SGE = 13, SMO_EXP = 14, SMO_LOG = 15,
    SMO_FRC = 19, SMO_DCL = 31, SMO_IFC = 41, SMO_ELSE = 42, SMO_ENDIF = 43,
    SMO_TEX = 66, SMO_DEF = 81, SMO_TEXL = 95
};

static uint32_t fbits(float f) {
    union { float f; uint32_t u; } u;
    u.f = f;
    return u.u;
}
static int sm3_rtype(uint32_t t) { return (int)(((t >> 28) & 7u) | ((t >> 8) & 24u)); }
static int sm3_op(uint32_t t) { return (int)(t & 0xFFFFu); }
static int sm3_nops(uint32_t t) { return (int)((t >> 24) & 15u); }
static int sm3_idx(uint32_t t) { return (int)(t & 0x7FFu); }
static bool sm3_mask_ok(int mask) {
    if (!mask) return true;
    int lo = 4, hi = -1;
    for (int i = 0; i < 4; i++) if (mask & (1 << i)) {
        if (i < lo) lo = i;
        if (i > hi) hi = i;
    }
    for (int i = 0; i < 4; i++)
        if (i >= lo && i <= hi && !(mask & (1 << i))) return false;
    return true;
}
static void eu_why(char *why, size_t cap, const char *msg) {
    if (why && cap) snprintf(why, cap, "%s", msg);
}

/* ============================================================
 * 1. Uncompacted 128-bit Gen9 EU instruction encoder (Align1)
 * ============================================================ */

void intelgpu_eu_encode_alu(uint32_t out[4], uint8_t opcode, uint8_t exec_size,
                            uint8_t cond_math, const intelgpu_eu_reg_t *dst,
                            const intelgpu_eu_reg_t *src0,
                            const intelgpu_eu_reg_t *src1, bool saturate)
{
    uint32_t w0 = 0, w1 = 0, w2 = 0, w3 = 0;

    /* Dword 0 (instruction bits 0..31). */
    w0 |= (uint32_t)(opcode & 0x7Fu);
    /* bit 8 AccessMode = 0 (Align1); bit 7 Reserved = 0. */
    w0 |= ((uint32_t)(exec_size & 7u)) << 21;
    w0 |= ((uint32_t)(cond_math & 0xFu)) << 24;
    if (saturate) w0 |= 1u << 31;

    /* Dword 1 (bits 32..63): destination fields plus src0 file/type. */
    if (dst) {
        w1 |= ((uint32_t)(dst->file & 3u)) << 3;       /* bits 36:35 */
        w1 |= ((uint32_t)(dst->hw_type & 0xFu)) << 5;  /* bits 40:37 */
        w1 |= ((uint32_t)(dst->subreg & 0x1Fu)) << 16; /* bits 52:48 */
        w1 |= ((uint32_t)(dst->reg & 0xFFu)) << 21;    /* bits 60:53 */
        w1 |= ((uint32_t)(dst->hstride & 3u)) << 29;   /* bits 62:61 */
        w1 |= ((uint32_t)(dst->address_mode & 1u)) << 31;
    }
    bool src0_imm = src0 && src0->file == INTELGPU_EU_FILE_IMM;
    bool src1_imm = src1 && src1->file == INTELGPU_EU_FILE_IMM;

    /* Dword 2 (bits 64..95): src0 address/region and src1 file/type. */
    if (src0) {
        w1 |= ((uint32_t)(src0->file & 3u)) << 9;       /* bits 42:41 */
        w1 |= ((uint32_t)(src0->hw_type & 0xFu)) << 11; /* bits 46:43 */
        if (!src0_imm) {
            w2 |= (uint32_t)(src0->subreg & 0x1Fu);       /* bits 68:64 */
            w2 |= ((uint32_t)(src0->reg & 0xFFu)) << 5;   /* bits 76:69 */
            w2 |= ((uint32_t)(src0->abs & 1u)) << 13;     /* bit 77 */
            w2 |= ((uint32_t)(src0->negate & 1u)) << 14;  /* bit 78 */
            w2 |= ((uint32_t)(src0->address_mode & 1u)) << 15;
            w2 |= ((uint32_t)(src0->hstride & 3u)) << 16; /* bits 81:80 */
            w2 |= ((uint32_t)(src0->width & 7u)) << 18;   /* bits 84:82 */
            w2 |= ((uint32_t)(src0->vstride & 0xFu)) << 21; /* bits 88:85 */
        }
    }
    if (src1) {
        w2 |= ((uint32_t)(src1->file & 3u)) << 25;       /* bits 90:89 */
        w2 |= ((uint32_t)(src1->hw_type & 0xFu)) << 27;  /* bits 94:91 */
        if (!src1_imm) {
            w3 |= (uint32_t)(src1->subreg & 0x1Fu);       /* bits 100:96 */
            w3 |= ((uint32_t)(src1->reg & 0xFFu)) << 5;   /* bits 108:101 */
            w3 |= ((uint32_t)(src1->abs & 1u)) << 13;     /* bit 109 */
            w3 |= ((uint32_t)(src1->negate & 1u)) << 14;  /* bit 110 */
            w3 |= ((uint32_t)(src1->address_mode & 1u)) << 15;
            w3 |= ((uint32_t)(src1->hstride & 3u)) << 16; /* bits 113:112 */
            w3 |= ((uint32_t)(src1->width & 7u)) << 18;   /* bits 116:114 */
            w3 |= ((uint32_t)(src1->vstride & 0xFu)) << 21; /* bits 120:117 */
        }
    }
    if (src0_imm) {
        w3 = src0->imm;
        /* Match Mesa's immediate encoding: unused src1 is ARF with the same
         * hardware type as src0. */
        if (!src1) w2 |= ((uint32_t)(src0->hw_type & 0xFu)) << 27;
    } else if (src1_imm) {
        w3 = src1->imm;
    }

    out[0] = w0;
    out[1] = w1;
    out[2] = w2;
    out[3] = w3;
}

void intelgpu_eu_encode_mov(uint32_t out[4], const intelgpu_eu_reg_t *dst,
                            const intelgpu_eu_reg_t *src0)
{
    intelgpu_eu_encode_alu(out, INTELGPU_EU_OP_MOV, 3, 0, dst, src0, NULL, false);
}
void intelgpu_eu_encode_add(uint32_t out[4], const intelgpu_eu_reg_t *dst,
                            const intelgpu_eu_reg_t *src0,
                            const intelgpu_eu_reg_t *src1)
{
    intelgpu_eu_encode_alu(out, INTELGPU_EU_OP_ADD, 3, 0, dst, src0, src1, false);
}
void intelgpu_eu_encode_sub(uint32_t out[4], const intelgpu_eu_reg_t *dst,
                            const intelgpu_eu_reg_t *src0,
                            const intelgpu_eu_reg_t *src1)
{
    if (src1) {
        intelgpu_eu_reg_t neg = *src1;
        neg.negate ^= 1;
        intelgpu_eu_encode_alu(out, INTELGPU_EU_OP_ADD, 3, 0, dst, src0, &neg, false);
    } else {
        intelgpu_eu_encode_alu(out, INTELGPU_EU_OP_ADD, 3, 0, dst, src0, NULL, false);
    }
}
void intelgpu_eu_encode_mul(uint32_t out[4], const intelgpu_eu_reg_t *dst,
                            const intelgpu_eu_reg_t *src0,
                            const intelgpu_eu_reg_t *src1)
{
    intelgpu_eu_encode_alu(out, INTELGPU_EU_OP_MUL, 3, 0, dst, src0, src1, false);
}
void intelgpu_eu_encode_pln(uint32_t out[4], const intelgpu_eu_reg_t *dst,
                            const intelgpu_eu_reg_t *src0,
                            const intelgpu_eu_reg_t *src1)
{
    intelgpu_eu_encode_alu(out, INTELGPU_EU_OP_PLN, 3, 0, dst, src0, src1, false);
}
void intelgpu_eu_encode_nop(uint32_t out[4])
{
    out[0] = INTELGPU_EU_OP_NOP;
    out[1] = 0;
    out[2] = 0;
    out[3] = 0;
}

void intelgpu_eu_encode_send(uint32_t out[4], uint8_t sfid, uint8_t exec_size,
                             const intelgpu_eu_reg_t *dst,
                             const intelgpu_eu_reg_t *src0,
                             uint32_t descriptor)
{
    uint32_t w0 = 0, w1 = 0, w2 = 0, w3 = descriptor;

    w0 |= (uint32_t)(INTELGPU_EU_OP_SEND & 0x7Fu);
    w0 |= ((uint32_t)(exec_size & 7u)) << 21;
    /* SEND places SFID in bits 27:24 (overlaying CondModifier). */
    w0 |= ((uint32_t)(sfid & 0xFu)) << 24;

    if (dst) {
        w1 |= ((uint32_t)(dst->file & 3u)) << 3;
        w1 |= ((uint32_t)(INTELGPU_EU_TYPE_UD & 0xFu)) << 5;  /* SEND dst is UD */
        w1 |= ((uint32_t)(dst->subreg & 0x1Fu)) << 16;
        w1 |= ((uint32_t)(dst->reg & 0xFFu)) << 21;
        w1 |= ((uint32_t)(dst->hstride & 3u)) << 29;
        w1 |= ((uint32_t)(dst->address_mode & 1u)) << 31;
    }
    if (src0) {
        w1 |= ((uint32_t)(src0->file & 3u)) << 9;
        w1 |= ((uint32_t)(INTELGPU_EU_TYPE_UD & 0xFu)) << 11; /* SEND src0 is UD */
        w2 |= (uint32_t)(src0->subreg & 0x1Fu);
        w2 |= ((uint32_t)(src0->reg & 0xFFu)) << 5;
        /* bit 77 (abs) selects a register descriptor; we always use the
         * immediate descriptor in bits 127:96, so it stays clear. */
        w2 |= ((uint32_t)(src0->address_mode & 1u)) << 15;
        w2 |= ((uint32_t)(src0->hstride & 3u)) << 16;
        w2 |= ((uint32_t)(src0->width & 7u)) << 18;
        w2 |= ((uint32_t)(src0->vstride & 0xFu)) << 21;
    }
    /* Src1 is the immediate descriptor (file IMM, type UD); bits 127:96 hold
     * the descriptor with the EOT bit at bit 31. */
    w2 |= ((uint32_t)(INTELGPU_EU_FILE_IMM & 3u)) << 25;
    w2 |= ((uint32_t)(INTELGPU_EU_TYPE_UD & 0xFu)) << 27;

    out[0] = w0;
    out[1] = w1;
    out[2] = w2;
    out[3] = w3;
}

uint32_t intelgpu_eu_urb_write_desc(uint32_t slots)
{
    if (slots < 1u || slots > 3u) return 0;
    uint32_t mlen = 1u + 4u * slots;
    return 0x80000000u |                  /* EOT */
           ((mlen & 0xFu) << 25) |        /* mlen bits 28:25 */
           (1u << 19) |                   /* header present */
           (1u << 4) |                    /* VUE global offset = 1 */
           7u;                            /* SIMD8 URB write opcode */
}
uint32_t intelgpu_eu_rt_write_desc(void) { return INTELGPU_EU_RT_WRITE_DESC; }

uint32_t intelgpu_eu_sampler_desc(uint32_t bti, uint32_t sampler, bool explicit_lod)
{
    uint32_t msg_type = explicit_lod ? 2u : 0u;   /* SAMPLE / SAMPLE_LOD */
    uint32_t mlen = explicit_lod ? 3u : 2u;
    return (bti & 0xFFu) |
           ((sampler & 0xFu) << 8) |
           ((msg_type & 0x1Fu) << 12) |
           (1u << 17) |                           /* SIMD8 low bit */
           (4u << 20) |                           /* response length = 4 GRFs */
           ((mlen & 0xFu) << 25);                 /* message length */
}

/* ============================================================
 * 2. Compact SM3 IR and parser
 * ============================================================ */
#define EU_MAX_IR 256
#define EU_MAX_TEMP 32
#define EU_MAX_INPUTS 16
#define EU_MAX_OUTPUTS 16
#define EU_MAX_SEMS 16
#define EU_MAX_CONST 256
#define EU_BODY_GRF_LIMIT 112

enum { OPK_TEMP, OPK_INPUT, OPK_CONST, OPK_OUTPUT, OPK_COLOR };
enum {
    IR_MOV, IR_ADD, IR_SUB, IR_MUL, IR_MAD, IR_DP3, IR_DP4,
    IR_RCP, IR_RSQ, IR_EXP, IR_LOG, IR_FRC, IR_TEX, IR_TEXL
};

typedef struct {
    uint8_t kind;
    uint8_t index;
    uint8_t swz;       /* 2 bits per component (4 components) */
    uint8_t negate;
    uint8_t abs;
    uint8_t mask;      /* destination write mask */
    uint8_t saturate;  /* destination saturate */
} eu_op_t;

typedef struct {
    uint8_t op;
    uint8_t nsrc;
    uint8_t sampler;   /* combined texture/sampler slot for IR_TEX/IR_TEXL */
    eu_op_t dst;
    eu_op_t src[3];
} eu_ir_t;

typedef struct {
    bool pixel;
    const float *viewport_consts;

    eu_ir_t ir[EU_MAX_IR];
    int nir;

    bool input_decl[EU_MAX_INPUTS], input_used[EU_MAX_INPUTS];
    bool sampler_decl[8], sampler_used[8];
    int max_sampler;
    bool has_tex;
    int ps_input_sem[EU_MAX_INPUTS];
    bool output_decl[EU_MAX_OUTPUTS], output_used[EU_MAX_OUTPUTS];
    int output_sem[EU_MAX_OUTPUTS];
    bool sem_used[EU_MAX_SEMS];
    bool temp_used[EU_MAX_TEMP];
    bool const_known[EU_MAX_CONST];
    uint32_t const_bits[EU_MAX_CONST][4];
    int max_const_row;
    int max_const_used;

    int input_grf[EU_MAX_INPUTS];
    int temp_grf[EU_MAX_TEMP];
    int output_grf[EU_MAX_OUTPUTS];
    int sem_slot[EU_MAX_SEMS];
    int interp_grf[EU_MAX_SEMS];
    int nsem;
    int var_order[EU_MAX_OUTPUTS];
    int nvar;
    int temp_grf_count;
    int setup_grf_base;
    int next_grf;
    int pos_block;
    int payload_mlen;
    uint32_t urb_desc;
    int tex_payload_grf, tex_resp_grf;
    int scratch_imm0, scratch_imm1, scratch_t0, scratch_t1;
} eu_state_t;

static uint8_t eu_swz_pack(uint32_t t) {
    uint8_t s = 0;
    for (int c = 0; c < 4; c++)
        s |= (uint8_t)(((t >> (16 + 2 * c)) & 3u) << (2 * c));
    return s;
}
static uint8_t eu_swz_get(uint8_t swz, int c) {
    return (uint8_t)((swz >> (2 * c)) & 3u);
}

static bool parse_src(eu_state_t *st, uint32_t t, eu_op_t *o,
                      char *why, size_t why_cap)
{
    memset(o, 0, sizeof *o);
    int rt = sm3_rtype(t), idx = sm3_idx(t);
    int mod = (int)((t >> 24) & 0xFu);
    uint8_t neg = 0, abs = 0;
    if (mod == 0) { }
    else if (mod == 1) neg = 1;
    else if (mod == 11) abs = 1;
    else if (mod == 12) { neg = 1; abs = 1; }
    else { eu_why(why, why_cap, "unsupported SM3 source modifier"); return false; }
    o->swz = eu_swz_pack(t);
    o->negate = neg;
    o->abs = abs;

    switch (rt) {
    case SMR_TEMP:
        if (idx < 0 || idx >= EU_MAX_TEMP) { eu_why(why, why_cap, "SM3 temp register out of range"); return false; }
        o->kind = OPK_TEMP; o->index = (uint8_t)idx;
        st->temp_used[idx] = true;
        return true;
    case SMR_INPUT:
        if (idx < 0 || idx >= EU_MAX_INPUTS) { eu_why(why, why_cap, "SM3 input register out of range"); return false; }
        if (st->pixel) {
            int sem = st->ps_input_sem[idx];
            if (sem < 0) { eu_why(why, why_cap, "undeclared pixel shader input"); return false; }
            st->sem_used[sem] = true;
        } else {
            st->input_decl[idx] = true;
        }
        st->input_used[idx] = true;
        o->kind = OPK_INPUT; o->index = (uint8_t)idx;
        return true;
    case SMR_CONST:
        if (idx < 0 || idx >= EU_MAX_CONST) { eu_why(why, why_cap, "SM3 constant row out of range"); return false; }
        if (!st->const_known[idx]) { eu_why(why, why_cap, "unknown SM3 constant row"); return false; }
        if (idx > st->max_const_used) st->max_const_used = idx;
        o->kind = OPK_CONST; o->index = (uint8_t)idx;
        return true;
    case SMR_OUTPUT:
        if (st->pixel) {
            if (idx != 0) { eu_why(why, why_cap, "pixel shader output index must be 0"); return false; }
            st->output_decl[0] = true; st->output_used[0] = true;
            o->kind = OPK_OUTPUT; o->index = 0;
            return true;
        }
        if (idx < 0 || idx >= EU_MAX_OUTPUTS) { eu_why(why, why_cap, "SM3 output register out of range"); return false; }
        if (idx > 0 && st->output_sem[idx] < 0) { eu_why(why, why_cap, "undeclared vertex shader output"); return false; }
        st->output_decl[idx] = true; st->output_used[idx] = true;
        o->kind = OPK_OUTPUT; o->index = (uint8_t)idx;
        return true;
    case SMR_COLOR:
        if (!st->pixel) { eu_why(why, why_cap, "color register used in vertex shader"); return false; }
        if (idx != 0) { eu_why(why, why_cap, "pixel color output index must be 0"); return false; }
        st->output_decl[0] = true; st->output_used[0] = true;
        o->kind = OPK_COLOR; o->index = 0;
        return true;
    case SMR_SAMPLER:
        eu_why(why, why_cap, "unsupported SM3 sampler source");
        return false;
    default:
        eu_why(why, why_cap, "invalid SM3 source register");
        return false;
    }
}

static bool parse_dst(eu_state_t *st, uint32_t t, eu_op_t *o,
                      char *why, size_t why_cap)
{
    memset(o, 0, sizeof *o);
    int rt = sm3_rtype(t), idx = sm3_idx(t);
    int mask = (int)((t >> 16) & 15u);
    int sat = (int)((t >> 20) & 1u);
    if (!sm3_mask_ok(mask)) { eu_why(why, why_cap, "non-contiguous SM3 destination mask"); return false; }
    o->mask = (uint8_t)mask;
    o->saturate = (uint8_t)sat;

    switch (rt) {
    case SMR_TEMP:
        if (idx < 0 || idx >= EU_MAX_TEMP) { eu_why(why, why_cap, "SM3 temp register out of range"); return false; }
        o->kind = OPK_TEMP; o->index = (uint8_t)idx;
        st->temp_used[idx] = true;
        return true;
    case SMR_OUTPUT:
        if (st->pixel) {
            if (idx != 0) { eu_why(why, why_cap, "pixel shader output index must be 0"); return false; }
            st->output_decl[0] = true; st->output_used[0] = true;
            o->kind = OPK_OUTPUT; o->index = 0;
            return true;
        }
        if (idx < 0 || idx >= EU_MAX_OUTPUTS) { eu_why(why, why_cap, "SM3 output register out of range"); return false; }
        if (idx > 0 && st->output_sem[idx] < 0) { eu_why(why, why_cap, "undeclared vertex shader output"); return false; }
        st->output_decl[idx] = true; st->output_used[idx] = true;
        o->kind = OPK_OUTPUT; o->index = (uint8_t)idx;
        return true;
    case SMR_COLOR:
        if (!st->pixel) { eu_why(why, why_cap, "color destination in vertex shader"); return false; }
        if (idx != 0) { eu_why(why, why_cap, "pixel color output index must be 0"); return false; }
        st->output_decl[0] = true; st->output_used[0] = true;
        o->kind = OPK_COLOR; o->index = 0;
        return true;
    default:
        eu_why(why, why_cap, "invalid SM3 destination register");
        return false;
    }
}

static bool parse_stage(eu_state_t *st, const gpu3d_stage_t *stage,
                        char *why, size_t why_cap)
{
    const uint32_t *w = stage->words;
    uint32_t nw = stage->nwords;
    uint32_t want = st->pixel ? 0xFFFF0300u : 0xFFFE0300u;
    if (!w || nw < 3) { eu_why(why, why_cap, "malformed SM3 token stream"); return false; }
    if (w[0] != want || w[nw - 1] != 0xFFFFu) {
        eu_why(why, why_cap, "malformed SM3 header/terminator");
        return false;
    }
    for (int i = 0; i < EU_MAX_INPUTS; i++) st->ps_input_sem[i] = -1;
    for (int i = 0; i < EU_MAX_OUTPUTS; i++) st->output_sem[i] = -1;
    for (int i = 0; i < EU_MAX_SEMS; i++) st->sem_slot[i] = -1;
    for (int i = 0; i < 8; i++) {
        st->sampler_decl[i] = false;
        st->sampler_used[i] = false;
    }
    st->max_sampler = -1;
    st->has_tex = false;
    st->max_const_row = -1;
    st->max_const_used = -1;

    /* Caller-provided constant rows are overlaid by SM3 DEF immediates. */
    if (stage->nconstants > EU_MAX_CONST) {
        eu_why(why, why_cap, "SM3 constant bank too large");
        return false;
    }
    if (stage->nconstants && !stage->constants) {
        eu_why(why, why_cap, "missing SM3 constant rows");
        return false;
    }
    for (uint32_t r = 0; r < stage->nconstants; r++) {
        for (int c = 0; c < 4; c++) st->const_bits[r][c] = fbits(stage->constants[r][c]);
        st->const_known[r] = true;
        if ((int)r > st->max_const_row) st->max_const_row = (int)r;
    }

    /* Pass 1: declarations, DEF constants, token-stream shape. */
    for (uint32_t pc = 1; pc < nw - 1;) {
        uint32_t t = w[pc];
        int op = sm3_op(t), n = sm3_nops(t);
        if (op == 0xFFFF) { eu_why(why, why_cap, "malformed SM3 stream (early terminator)"); return false; }
        if (pc + 1u + (uint32_t)n > nw - 1u) { eu_why(why, why_cap, "truncated SM3 token"); return false; }
        if (op == SMO_DCL) {
            if (n != 2) { eu_why(why, why_cap, "malformed SM3 DCL"); return false; }
            uint32_t usage = w[pc + 1], d = w[pc + 2];
            int rt = sm3_rtype(d), idx = sm3_idx(d);
            if (st->pixel) {
                if (rt == SMR_INPUT) {
                    if (idx < 0 || idx >= EU_MAX_INPUTS) { eu_why(why, why_cap, "pixel input out of range"); return false; }
                    int sem = (int)((usage >> 16) & 31u);
                    if (sem >= EU_MAX_SEMS) { eu_why(why, why_cap, "pixel input semantic out of range"); return false; }
                    if (st->ps_input_sem[idx] >= 0 && st->ps_input_sem[idx] != sem) {
                        eu_why(why, why_cap, "conflicting pixel input declaration"); return false;
                    }
                    st->ps_input_sem[idx] = sem;
                    st->input_decl[idx] = true;
                    st->sem_used[sem] = true;
                } else if (rt == SMR_OUTPUT || rt == SMR_COLOR) {
                    if (idx != 0) { eu_why(why, why_cap, "pixel output index out of range"); return false; }
                    st->output_decl[0] = true;
                    st->output_used[0] = true;
                } else if (rt == SMR_SAMPLER) {
                    if (idx < 0 || idx >= 8) { eu_why(why, why_cap, "sampler index out of range"); return false; }
                    /* D3D9 DCL sampler texture-type field: only 2D supported. */
                    if ((usage & 0x78000000u) != (2u << 27)) {
                        eu_why(why, why_cap, "unsupported sampler texture type");
                        return false;
                    }
                    st->sampler_decl[idx] = true;
                } else { eu_why(why, why_cap, "unsupported pixel DCL"); return false; }
            } else {
                if (rt == SMR_INPUT) {
                    if (idx < 0 || idx >= EU_MAX_INPUTS) { eu_why(why, why_cap, "vertex input out of range"); return false; }
                    st->input_decl[idx] = true;
                } else if (rt == SMR_OUTPUT) {
                    if (idx < 0 || idx >= EU_MAX_OUTPUTS) { eu_why(why, why_cap, "vertex output out of range"); return false; }
                    if (idx == 0) {
                        st->output_decl[0] = true;
                        st->output_used[0] = true;
                    } else {
                        int sem = (int)((usage >> 16) & 31u);
                        if (sem >= EU_MAX_SEMS) { eu_why(why, why_cap, "vertex output semantic out of range"); return false; }
                        if (st->output_sem[idx] >= 0 && st->output_sem[idx] != sem) {
                            eu_why(why, why_cap, "conflicting vertex output declaration"); return false;
                        }
                        st->output_sem[idx] = sem;
                        st->output_decl[idx] = true;
                        st->output_used[idx] = true;
                        st->sem_used[sem] = true;
                    }
                } else { eu_why(why, why_cap, "unsupported vertex DCL"); return false; }
            }
        } else if (op == SMO_DEF) {
            if (n != 5) { eu_why(why, why_cap, "malformed SM3 DEF"); return false; }
            uint32_t d = w[pc + 1];
            int rt = sm3_rtype(d), idx = sm3_idx(d);
            if (rt != SMR_CONST || idx < 0 || idx >= EU_MAX_CONST) {
                eu_why(why, why_cap, "SM3 DEF row out of range"); return false;
            }
            for (int c = 0; c < 4; c++) st->const_bits[idx][c] = w[pc + 2 + (uint32_t)c];
            st->const_known[idx] = true;
            if (idx > st->max_const_row) st->max_const_row = idx;
        }
        pc += 1u + (uint32_t)n;
    }

    /* Pass 2: executable instructions into compact IR. */
    for (uint32_t pc = 1; pc < nw - 1;) {
        uint32_t t = w[pc];
        int op = sm3_op(t), n = sm3_nops(t);
        if (op == SMO_DCL || op == SMO_DEF) { pc += 1u + (uint32_t)n; continue; }
        int need = 0, irop = -1;
        switch (op) {
        case SMO_MOV: irop = IR_MOV; need = 2; break;
        case SMO_ADD: irop = IR_ADD; need = 3; break;
        case SMO_SUB: irop = IR_SUB; need = 3; break;
        case SMO_MUL: irop = IR_MUL; need = 3; break;
        case SMO_MAD: irop = IR_MAD; need = 4; break;
        case SMO_DP3: irop = IR_DP3; need = 3; break;
        case SMO_DP4: irop = IR_DP4; need = 3; break;
        case SMO_RCP: irop = IR_RCP; need = 2; break;
        case SMO_RSQ: irop = IR_RSQ; need = 2; break;
        case SMO_EXP: irop = IR_EXP; need = 2; break;
        case SMO_LOG: irop = IR_LOG; need = 2; break;
        case SMO_FRC: irop = IR_FRC; need = 2; break;
        case SMO_TEX: irop = IR_TEX; need = 3; break;
        case SMO_TEXL: irop = IR_TEXL; need = 3; break;
        case SMO_IFC: case SMO_ELSE: case SMO_ENDIF:
            eu_why(why, why_cap, "unsupported SM3 flow control");
            return false;
        case SMO_MIN: case SMO_MAX: case SMO_SLT: case SMO_SGE:
            eu_why(why, why_cap, "unsupported SM3 MIN/MAX/SLT/SGE");
            return false;
        default:
            eu_why(why, why_cap, "unsupported SM3 token");
            return false;
        }
        if (n != need) { eu_why(why, why_cap, "malformed SM3 token arity"); return false; }
        eu_ir_t ir;
        memset(&ir, 0, sizeof ir);
        ir.op = (uint8_t)irop;
        if (!parse_dst(st, w[pc + 1], &ir.dst, why, why_cap)) return false;
        if (irop == IR_TEX || irop == IR_TEXL) {
            if (!st->pixel) { eu_why(why, why_cap, "vertex texture sampling unsupported"); return false; }
            if (((t >> 16) & 0xFFu) != 0u) {
                eu_why(why, why_cap, "unsupported TEX project/bias control");
                return false;
            }
            if (!parse_src(st, w[pc + 2], &ir.src[0], why, why_cap)) return false;
            uint32_t stok = w[pc + 3];
            if (sm3_rtype(stok) != SMR_SAMPLER) {
                eu_why(why, why_cap, "texture instruction missing sampler");
                return false;
            }
            int slot = sm3_idx(stok);
            if (slot < 0 || slot >= 8 || !st->sampler_decl[slot]) {
                eu_why(why, why_cap, "undeclared sampler slot");
                return false;
            }
            st->sampler_used[slot] = true;
            if (slot > st->max_sampler) st->max_sampler = slot;
            if (((stok >> 24) & 0xFu) != 0u || ((stok >> 16) & 0xFFu) != 0xE4u) {
                eu_why(why, why_cap, "unsupported sampler swizzle/modifier");
                return false;
            }
            ir.sampler = (uint8_t)slot;
            ir.nsrc = 1;
            st->has_tex = true;
        } else {
            ir.nsrc = (uint8_t)(need - 1);
            for (int i = 0; i < need - 1; i++)
                if (!parse_src(st, w[pc + 2 + (uint32_t)i], &ir.src[i], why, why_cap)) return false;
        }
        if (ir.dst.saturate &&
            !(irop == IR_MOV || irop == IR_ADD || irop == IR_SUB || irop == IR_MUL ||
              irop == IR_MAD || irop == IR_DP3 || irop == IR_DP4)) {
            eu_why(why, why_cap, "unsupported SM3 saturate combination");
            return false;
        }
        if (ir.dst.mask) {
            if (st->nir >= EU_MAX_IR) { eu_why(why, why_cap, "SM3 instruction limit exceeded"); return false; }
            st->ir[st->nir++] = ir;
        }
        pc += 1u + (uint32_t)n;
    }
    if (!st->pixel && !st->output_used[0]) {
        eu_why(why, why_cap, "vertex shader missing POSITION output");
        return false;
    }
    return true;
}

/* ============================================================
 * 3. GRF allocation / temp budget
 * ============================================================ */
static bool plan_grfs(eu_state_t *st, char *why, size_t why_cap)
{
    for (int i = 0; i < EU_MAX_INPUTS; i++) st->input_grf[i] = -1;
    for (int i = 0; i < EU_MAX_TEMP; i++) st->temp_grf[i] = -1;
    for (int i = 0; i < EU_MAX_OUTPUTS; i++) st->output_grf[i] = -1;
    for (int i = 0; i < EU_MAX_SEMS; i++) st->interp_grf[i] = -1;
    st->temp_grf_count = 0;
    st->setup_grf_base = 4;

    if (!st->pixel) {
        int max_in = -1;
        for (int i = 0; i < EU_MAX_INPUTS; i++)
            if (st->input_decl[i] || st->input_used[i]) max_in = i;
        for (int i = 0; i <= max_in; i++) st->input_grf[i] = 2 + 4 * i;
        int next = 2 + 4 * (max_in + 1);
        for (int t = 0; t < EU_MAX_TEMP; t++) if (st->temp_used[t]) {
            st->temp_grf[t] = next;
            next += 4;
            st->temp_grf_count += 4;
        }
        if (!st->output_used[0]) { eu_why(why, why_cap, "vertex shader missing POSITION output"); return false; }
        st->output_grf[0] = next;
        st->pos_block = next;
        next += 4;
        if (next > EU_BODY_GRF_LIMIT) { eu_why(why, why_cap, "temporary GRF budget exceeded"); return false; }

        int list[EU_MAX_OUTPUTS], cnt = 0;
        for (int i = 1; i < EU_MAX_OUTPUTS; i++) if (st->output_used[i]) {
            if (st->output_sem[i] < 0) { eu_why(why, why_cap, "undeclared vertex shader output"); return false; }
            if (cnt >= EU_MAX_OUTPUTS) { eu_why(why, why_cap, "too many vertex outputs"); return false; }
            list[cnt++] = i;
        }
        for (int a = 0; a < cnt; a++) for (int b = a + 1; b < cnt; b++)
            if (st->output_sem[list[a]] == st->output_sem[list[b]]) {
                eu_why(why, why_cap, "duplicate vertex output semantic");
                return false;
            }
        for (int a = 1; a < cnt; a++) {
            int v = list[a], b = a - 1;
            while (b >= 0 && (st->output_sem[list[b]] > st->output_sem[v] ||
                              (st->output_sem[list[b]] == st->output_sem[v] && list[b] > v))) {
                list[b + 1] = list[b];
                b--;
            }
            list[b + 1] = v;
        }
        st->nvar = cnt;
        for (int k = 0; k < cnt; k++) {
            st->var_order[k] = list[k];
            st->output_grf[list[k]] = next;
            next += 4;
            if (next > EU_BODY_GRF_LIMIT) { eu_why(why, why_cap, "temporary GRF budget exceeded"); return false; }
        }
        int slots = 1 + cnt;
        if (slots > 3) { eu_why(why, why_cap, "vertex output slots exceed EOT payload"); return false; }
        st->payload_mlen = 1 + 4 * slots;
        st->urb_desc = intelgpu_eu_urb_write_desc((uint32_t)slots);
        if (!st->urb_desc) { eu_why(why, why_cap, "invalid URB write descriptor"); return false; }
        st->scratch_imm0 = next++;
        st->scratch_imm1 = next++;
        st->scratch_t0 = next++;
        st->scratch_t1 = next++;
        if (next > EU_BODY_GRF_LIMIT) { eu_why(why, why_cap, "temporary GRF budget exceeded"); return false; }
        st->next_grf = next;
        return true;
    }

    /* Pixel shader: g0..g3 payload header/coords, setup data, interp blocks. */
    int nsem = 0;
    for (int sem = 0; sem < EU_MAX_SEMS; sem++) if (st->sem_used[sem]) {
        st->sem_slot[sem] = nsem++;
    }
    st->nsem = nsem;
    if (4 + 2 * nsem > EU_BODY_GRF_LIMIT) { eu_why(why, why_cap, "pixel setup GRF budget exceeded"); return false; }
    int interp_base = 4 + 2 * nsem;
    for (int k = 0; k < nsem; k++) st->interp_grf[k] = interp_base + 4 * k;
    int next = interp_base + 4 * nsem;
    if (next > EU_BODY_GRF_LIMIT) { eu_why(why, why_cap, "pixel interpolation GRF budget exceeded"); return false; }
    for (int t = 0; t < EU_MAX_TEMP; t++) if (st->temp_used[t]) {
        st->temp_grf[t] = next;
        next += 4;
        st->temp_grf_count += 4;
    }
    if (next > EU_BODY_GRF_LIMIT) { eu_why(why, why_cap, "temporary GRF budget exceeded"); return false; }
    st->tex_payload_grf = st->tex_resp_grf = -1;
    if (st->has_tex) {
        /* SEND sampler payload (2-3 GRFs) and 4-GRF response scratch; both
         * bases are 4-GRF aligned and stay below the EOT payload at g112. */
        next = (next + 3) & ~3;
        st->tex_payload_grf = next;
        next += 4;
        st->tex_resp_grf = next;
        next += 4;
        if (next > EU_BODY_GRF_LIMIT) { eu_why(why, why_cap, "texture GRF budget exceeded"); return false; }
    }
    st->scratch_imm0 = next++;
    st->scratch_imm1 = next++;
    st->scratch_t0 = next++;
    st->scratch_t1 = next++;
    if (next > EU_BODY_GRF_LIMIT) { eu_why(why, why_cap, "temporary GRF budget exceeded"); return false; }
    st->next_grf = next;
    st->urb_desc = 0;
    return true;
}

/* ============================================================
 * 4. Lowering to SIMD8 scalar Gen9 EU instructions
 * ============================================================ */
typedef struct {
    eu_state_t *st;
    uint32_t *out;
    uint32_t cap_words;
    uint32_t nwords;
    bool count;
    bool failed;
    char *why;
    size_t why_cap;
} eu_emit_t;

static void eu_put(eu_emit_t *e, const uint32_t w[4])
{
    if (e->failed) return;
    if (e->count) { e->nwords += 4; return; }
    if (e->nwords + 4 > e->cap_words) {
        e->failed = true;
        eu_why(e->why, e->why_cap, "output capacity exceeded");
        return;
    }
    for (int i = 0; i < 4; i++) e->out[e->nwords + (uint32_t)i] = w[i];
    e->nwords += 4;
}
static void eu_fail(eu_emit_t *e, const char *msg)
{
    if (!e->failed) { e->failed = true; eu_why(e->why, e->why_cap, msg); }
}

static intelgpu_eu_reg_t reg_dense_mod(int nr, uint8_t neg, uint8_t abs)
{
    intelgpu_eu_reg_t r;
    memset(&r, 0, sizeof r);
    r.file = INTELGPU_EU_FILE_GRF;
    r.hw_type = INTELGPU_EU_TYPE_F;
    r.reg = (uint8_t)nr;
    r.subreg = 0;
    r.hstride = INTELGPU_EU_HSTRIDE_1;
    r.width = INTELGPU_EU_WIDTH_8;
    r.vstride = INTELGPU_EU_VSTRIDE_8;
    r.negate = neg;
    r.abs = abs;
    return r;
}
static intelgpu_eu_reg_t reg_dst_grf(int nr) { return reg_dense_mod(nr, 0, 0); }
static intelgpu_eu_reg_t reg_scalar_grf(int nr, uint8_t byte_subreg)
{
    intelgpu_eu_reg_t r;
    memset(&r, 0, sizeof r);
    r.file = INTELGPU_EU_FILE_GRF;
    r.hw_type = INTELGPU_EU_TYPE_F;
    r.reg = (uint8_t)nr;
    r.subreg = byte_subreg;
    r.hstride = 0;
    r.width = 0;
    r.vstride = 0;
    return r;
}
static intelgpu_eu_reg_t reg_imm_f(uint32_t bits)
{
    intelgpu_eu_reg_t r;
    memset(&r, 0, sizeof r);
    r.file = INTELGPU_EU_FILE_IMM;
    r.hw_type = INTELGPU_EU_TYPE_F;
    r.imm = bits;
    return r;
}
static intelgpu_eu_reg_t reg_null_f(void)
{
    intelgpu_eu_reg_t r;
    memset(&r, 0, sizeof r);
    r.file = INTELGPU_EU_FILE_ARF;
    r.hw_type = INTELGPU_EU_TYPE_F;
    r.reg = 0;
    r.hstride = INTELGPU_EU_HSTRIDE_1;
    r.width = INTELGPU_EU_WIDTH_8;
    r.vstride = INTELGPU_EU_VSTRIDE_8;
    return r;
}

static void emit_alu(eu_emit_t *e, uint8_t opcode, uint8_t cond_math,
                     const intelgpu_eu_reg_t *dst,
                     const intelgpu_eu_reg_t *src0,
                     const intelgpu_eu_reg_t *src1, bool sat)
{
    uint32_t w[4];
    intelgpu_eu_encode_alu(w, opcode, 3, cond_math, dst, src0, src1, sat);
    eu_put(e, w);
}
static void emit_mov_imm(eu_emit_t *e, int dst_grf, uint32_t bits)
{
    intelgpu_eu_reg_t d = reg_dst_grf(dst_grf), s = reg_imm_f(bits);
    emit_alu(e, INTELGPU_EU_OP_MOV, 0, &d, &s, NULL, false);
}
static void emit_copy(eu_emit_t *e, int dst_grf, int src_grf)
{
    intelgpu_eu_reg_t d = reg_dst_grf(dst_grf), s = reg_dense_mod(src_grf, 0, 0);
    emit_alu(e, INTELGPU_EU_OP_MOV, 0, &d, &s, NULL, false);
}

typedef struct {
    bool is_const;
    uint32_t imm;
    int grf;
    uint8_t negate, abs;
} eu_src_t;

static bool get_src_comp(const eu_state_t *st, const eu_op_t *o, int comp, eu_src_t *out)
{
    memset(out, 0, sizeof *out);
    int swzi = (int)eu_swz_get(o->swz, comp);
    if (o->kind == OPK_CONST) {
        uint32_t bits = st->const_bits[o->index][swzi];
        if (o->abs) bits &= 0x7FFFFFFFu;
        if (o->negate) bits ^= 0x80000000u;
        out->is_const = true;
        out->imm = bits;
        return true;
    }
    int base = -1;
    switch (o->kind) {
    case OPK_TEMP: base = st->temp_grf[o->index]; break;
    case OPK_INPUT:
        if (st->pixel) {
            int sem = st->ps_input_sem[o->index];
            if (sem < 0) return false;
            int slot = st->sem_slot[sem];
            if (slot < 0) return false;
            base = st->interp_grf[slot];
        } else base = st->input_grf[o->index];
        break;
    case OPK_OUTPUT:
        if (st->pixel) base = INTELGPU_EU_EOT_GRF;
        else base = st->output_grf[o->index];
        break;
    case OPK_COLOR: base = INTELGPU_EU_EOT_GRF; break;
    default: return false;
    }
    if (base < 0) return false;
    out->grf = base + swzi;
    out->negate = o->negate;
    out->abs = o->abs;
    return true;
}

static bool get_dst_base(const eu_state_t *st, const eu_op_t *o, int *base)
{
    switch (o->kind) {
    case OPK_TEMP: *base = st->temp_grf[o->index]; return *base >= 0;
    case OPK_OUTPUT:
        if (st->pixel) { *base = INTELGPU_EU_EOT_GRF; return true; }
        *base = st->output_grf[o->index];
        return *base >= 0;
    case OPK_COLOR:
        if (!st->pixel) return false;
        *base = INTELGPU_EU_EOT_GRF;
        return true;
    default:
        return false;
    }
}

static bool prep_src(eu_emit_t *e, const eu_src_t *s, int imm_grf, intelgpu_eu_reg_t *out)
{
    if (s->is_const) {
        emit_mov_imm(e, imm_grf, s->imm);
        *out = reg_dense_mod(imm_grf, 0, 0);
    } else {
        *out = reg_dense_mod(s->grf, s->negate, s->abs);
    }
    return !e->failed || e->count;
}

static bool lower_ir(eu_emit_t *e, const eu_ir_t *ir)
{
    eu_state_t *st = e->st;
    int dbase = 0;
    if (!get_dst_base(st, &ir->dst, &dbase)) { eu_fail(e, "unmapped SM3 destination"); return false; }

    switch (ir->op) {
    case IR_MOV: {
        for (int d = 0; d < 4; d++) if (ir->dst.mask & (1 << d)) {
            eu_src_t s; if (!get_src_comp(st, &ir->src[0], d, &s)) { eu_fail(e, "unmapped source"); return false; }
            intelgpu_eu_reg_t a, dd = reg_dst_grf(dbase + d);
            if (!prep_src(e, &s, st->scratch_imm0, &a)) return false;
            emit_alu(e, INTELGPU_EU_OP_MOV, 0, &dd, &a, NULL, ir->dst.saturate != 0);
        }
        return true;
    }
    case IR_ADD: case IR_SUB: case IR_MUL: {
        uint8_t op = (ir->op == IR_MUL) ? INTELGPU_EU_OP_MUL : INTELGPU_EU_OP_ADD;
        for (int d = 0; d < 4; d++) if (ir->dst.mask & (1 << d)) {
            eu_src_t s0, s1;
            if (!get_src_comp(st, &ir->src[0], d, &s0) || !get_src_comp(st, &ir->src[1], d, &s1)) {
                eu_fail(e, "unmapped source"); return false;
            }
            intelgpu_eu_reg_t a, b, dd = reg_dst_grf(dbase + d);
            if (!prep_src(e, &s0, st->scratch_imm0, &a)) return false;
            if (!prep_src(e, &s1, st->scratch_imm1, &b)) return false;
            if (ir->op == IR_SUB) b.negate ^= 1;
            emit_alu(e, op, 0, &dd, &a, &b, ir->dst.saturate != 0);
        }
        return true;
    }
    case IR_MAD: {
        for (int d = 0; d < 4; d++) if (ir->dst.mask & (1 << d)) {
            eu_src_t s0, s1, s2;
            if (!get_src_comp(st, &ir->src[0], d, &s0) ||
                !get_src_comp(st, &ir->src[1], d, &s1) ||
                !get_src_comp(st, &ir->src[2], d, &s2)) {
                eu_fail(e, "unmapped source"); return false;
            }
            intelgpu_eu_reg_t a, b, c, tmp = reg_dst_grf(st->scratch_t0), dd = reg_dst_grf(dbase + d);
            if (!prep_src(e, &s0, st->scratch_imm0, &a)) return false;
            if (!prep_src(e, &s1, st->scratch_imm1, &b)) return false;
            emit_alu(e, INTELGPU_EU_OP_MUL, 0, &tmp, &a, &b, false);
            if (!prep_src(e, &s2, st->scratch_imm0, &c)) return false;
            emit_alu(e, INTELGPU_EU_OP_ADD, 0, &dd, &tmp, &c, ir->dst.saturate != 0);
        }
        return true;
    }
    case IR_DP3: case IR_DP4: {
        int n = (ir->op == IR_DP3) ? 3 : 4;
        for (int i = 0; i < n; i++) {
            eu_src_t s0, s1;
            if (!get_src_comp(st, &ir->src[0], i, &s0) || !get_src_comp(st, &ir->src[1], i, &s1)) {
                eu_fail(e, "unmapped source"); return false;
            }
            intelgpu_eu_reg_t a, b;
            if (!prep_src(e, &s0, st->scratch_imm0, &a)) return false;
            if (!prep_src(e, &s1, st->scratch_imm1, &b)) return false;
            if (i == 0) {
                intelgpu_eu_reg_t acc = reg_dst_grf(st->scratch_t0);
                emit_alu(e, INTELGPU_EU_OP_MUL, 0, &acc, &a, &b, false);
            } else {
                intelgpu_eu_reg_t prod = reg_dst_grf(st->scratch_t1);
                intelgpu_eu_reg_t acc = reg_dst_grf(st->scratch_t0);
                intelgpu_eu_reg_t accs = reg_dense_mod(st->scratch_t0, 0, 0);
                emit_alu(e, INTELGPU_EU_OP_MUL, 0, &prod, &a, &b, false);
                emit_alu(e, INTELGPU_EU_OP_ADD, 0, &acc, &accs, &prod, false);
            }
        }
        for (int d = 0; d < 4; d++) if (ir->dst.mask & (1 << d)) {
            intelgpu_eu_reg_t dd = reg_dst_grf(dbase + d);
            intelgpu_eu_reg_t accs = reg_dense_mod(st->scratch_t0, 0, 0);
            emit_alu(e, INTELGPU_EU_OP_MOV, 0, &dd, &accs, NULL, ir->dst.saturate != 0);
        }
        return true;
    }
    case IR_RCP: case IR_RSQ: case IR_EXP: case IR_LOG: {
        uint8_t fn = INTELGPU_EU_MATH_INV;
        if (ir->op == IR_RSQ) fn = INTELGPU_EU_MATH_RSQ;
        else if (ir->op == IR_EXP) fn = INTELGPU_EU_MATH_EXP;
        else if (ir->op == IR_LOG) fn = INTELGPU_EU_MATH_LOG;
        for (int d = 0; d < 4; d++) if (ir->dst.mask & (1 << d)) {
            eu_src_t s;
            if (!get_src_comp(st, &ir->src[0], d, &s)) { eu_fail(e, "unmapped source"); return false; }
            intelgpu_eu_reg_t a, dd = reg_dst_grf(dbase + d), nul = reg_null_f();
            if (!prep_src(e, &s, st->scratch_imm0, &a)) return false;
            emit_alu(e, INTELGPU_EU_OP_MATH, fn, &dd, &a, &nul, false);
        }
        return true;
    }
    case IR_FRC: {
        for (int d = 0; d < 4; d++) if (ir->dst.mask & (1 << d)) {
            eu_src_t s;
            if (!get_src_comp(st, &ir->src[0], d, &s)) { eu_fail(e, "unmapped source"); return false; }
            intelgpu_eu_reg_t a, dd = reg_dst_grf(dbase + d);
            if (!prep_src(e, &s, st->scratch_imm0, &a)) return false;
            emit_alu(e, INTELGPU_EU_OP_FRC, 0, &dd, &a, NULL, false);
        }
        return true;
    }
    case IR_TEX: case IR_TEXL: {
        if (!st->pixel || st->tex_payload_grf < 0 || st->tex_resp_grf < 0) {
            eu_fail(e, "texture sampling not planned for this stage");
            return false;
        }
        /* Payload order: SAMPLE [U,V], SAMPLE_LOD [LOD,U,V].  SM3 TEXL takes
         * the LOD from the coordinate source's swizzled w component. */
        int comps[3];
        int ncomp;
        if (ir->op == IR_TEXL) {
            comps[0] = 3; comps[1] = 0; comps[2] = 1; ncomp = 3;
        } else {
            comps[0] = 0; comps[1] = 1; ncomp = 2;
        }
        for (int k = 0; k < ncomp; k++) {
            eu_src_t s;
            if (!get_src_comp(st, &ir->src[0], comps[k], &s)) {
                eu_fail(e, "unmapped texture coordinate");
                return false;
            }
            intelgpu_eu_reg_t a, dd = reg_dst_grf(st->tex_payload_grf + k);
            if (!prep_src(e, &s, st->scratch_imm0, &a)) return false;
            emit_alu(e, INTELGPU_EU_OP_MOV, 0, &dd, &a, NULL, false);
        }
        intelgpu_eu_reg_t sdst = reg_dense_mod(st->tex_resp_grf, 0, 0);
        intelgpu_eu_reg_t ssrc = reg_dense_mod(st->tex_payload_grf, 0, 0);
        uint32_t desc = intelgpu_eu_sampler_desc((uint32_t)ir->sampler + 1u,
                                                 (uint32_t)ir->sampler,
                                                 ir->op == IR_TEXL);
        uint32_t w[4];
        intelgpu_eu_encode_send(w, 2, 3, &sdst, &ssrc, desc);
        eu_put(e, w);
        /* Copy only destination-masked components from the 4-GRF response. */
        for (int d = 0; d < 4; d++) if (ir->dst.mask & (1 << d)) {
            emit_copy(e, dbase + d, st->tex_resp_grf + d);
        }
        return true;
    }
    default:
        eu_fail(e, "unknown IR instruction");
        return false;
    }
}

static bool emit_all(eu_emit_t *e)
{
    eu_state_t *st = e->st;

    if (!st->pixel) {
        /* Zero initialise output blocks (SM3 unwritten outputs read as zero). */
        for (int i = 0; i < EU_MAX_OUTPUTS; i++) if (st->output_used[i]) {
            int b = st->output_grf[i];
            if (b < 0) { eu_fail(e, "unmapped output block"); return false; }
            for (int c = 0; c < 4; c++) emit_mov_imm(e, b + c, 0);
        }
        for (int i = 0; i < st->nir; i++) if (!lower_ir(e, &st->ir[i])) return false;
        if (e->failed) return false;

        /* VS epilogue: half-pixel undo using supplied viewport constants. */
        uint32_t inv_w = 0, inv_h = 0;
        if (st->viewport_consts) {
            inv_w = fbits(st->viewport_consts[0]);
            inv_h = fbits(st->viewport_consts[1]) ^ 0x80000000u;
        }
        int pos = st->pos_block;
        {
            intelgpu_eu_reg_t d, a, b;
            d = reg_dst_grf(st->scratch_t0);
            a = reg_dense_mod(pos + 3, 0, 0);
            b = reg_imm_f(inv_w);
            emit_alu(e, INTELGPU_EU_OP_MUL, 0, &d, &a, &b, false);
            d = reg_dst_grf(pos + 0);
            a = reg_dense_mod(st->scratch_t0, 0, 0);
            b = reg_dense_mod(pos + 0, 0, 0);
            emit_alu(e, INTELGPU_EU_OP_ADD, 0, &d, &a, &b, false);
            d = reg_dst_grf(st->scratch_t0);
            a = reg_dense_mod(pos + 3, 0, 0);
            b = reg_imm_f(inv_h);
            emit_alu(e, INTELGPU_EU_OP_MUL, 0, &d, &a, &b, false);
            d = reg_dst_grf(pos + 1);
            a = reg_dense_mod(st->scratch_t0, 0, 0);
            b = reg_dense_mod(pos + 1, 0, 0);
            emit_alu(e, INTELGPU_EU_OP_ADD, 0, &d, &a, &b, false);
        }
        if (e->failed) return false;

        /* Copy URB handle (R1) to g112, POSITION to g113..g116, then varyings
         * sorted by semantic to the following payload GRFs. */
        emit_copy(e, INTELGPU_EU_EOT_GRF, 1);
        int payload = (int)INTELGPU_EU_EOT_GRF + 1;
        for (int c = 0; c < 4; c++) emit_copy(e, payload + c, pos + c);
        payload += 4;
        for (int k = 0; k < st->nvar; k++) {
            int reg = st->var_order[k];
            int b = st->output_grf[reg];
            if (b < 0) { eu_fail(e, "unmapped varying output"); return false; }
            for (int c = 0; c < 4; c++) emit_copy(e, payload + c, b + c);
            payload += 4;
        }
        if (e->failed) return false;
        if (payload != (int)INTELGPU_EU_EOT_GRF + st->payload_mlen) {
            eu_fail(e, "internal vertex payload size mismatch");
            return false;
        }
        intelgpu_eu_reg_t dst = reg_null_f(), src0 = reg_dense_mod(INTELGPU_EU_EOT_GRF, 0, 0);
        uint32_t w[4];
        intelgpu_eu_encode_send(w, 6, 3, &dst, &src0, st->urb_desc);
        eu_put(e, w);
        return !e->failed || e->count;
    }

    /* Pixel shader prolog: one PLN(8) per component of each input semantic. */
    for (int k = 0; k < st->nsem; k++) {
        int setup = st->setup_grf_base + 2 * k;
        int dstbase = st->interp_grf[k];
        for (int c = 0; c < 4; c++) {
            intelgpu_eu_reg_t dst = reg_dst_grf(dstbase + c);
            intelgpu_eu_reg_t s0 = reg_scalar_grf(setup + (c >> 1), (uint8_t)((c & 1) * 16));
            intelgpu_eu_reg_t s1 = reg_dense_mod(2, 0, 0); /* R2; R3 implied */
            emit_alu(e, INTELGPU_EU_OP_PLN, 0, &dst, &s0, &s1, false);
        }
    }
    if (e->failed) return false;
    /* Initialize output payload g112..g115 to zero. */
    for (int c = 0; c < 4; c++) emit_mov_imm(e, (int)INTELGPU_EU_EOT_GRF + c, 0);
    for (int i = 0; i < st->nir; i++) if (!lower_ir(e, &st->ir[i])) return false;
    if (e->failed) return false;
    {
        intelgpu_eu_reg_t dst = reg_null_f(), src0 = reg_dense_mod(INTELGPU_EU_EOT_GRF, 0, 0);
        uint32_t w[4];
        intelgpu_eu_encode_send(w, 5, 3, &dst, &src0, INTELGPU_EU_RT_WRITE_DESC);
        eu_put(e, w);
    }
    return !e->failed || e->count;
}

/* ============================================================
 * 5. Public compiler entry point
 * ============================================================ */
bool intelgpu_eu_compile(const gpu3d_stage_t *stage, bool pixel,
                         const float *viewport_consts,
                         uint32_t out_words[], uint32_t cap_words,
                         uint32_t *out_nwords, intelgpu_eu_meta_t *meta,
                         char *why, size_t why_cap)
{
    if (why && why_cap) why[0] = 0;
    if (out_nwords) *out_nwords = 0;
    if (meta) { memset(meta, 0, sizeof *meta); meta->pixel = pixel; }

    eu_state_t st;
    memset(&st, 0, sizeof st);
    st.pixel = pixel;
    st.viewport_consts = viewport_consts;

    if (!stage) {
        eu_why(why, why_cap, "null SM3 stage");
        if (meta) meta->error = true;
        return false;
    }
    if (!out_words || !cap_words) {
        eu_why(why, why_cap, "output capacity is zero");
        if (meta) meta->error = true;
        return false;
    }

    if (!parse_stage(&st, stage, why, why_cap) || !plan_grfs(&st, why, why_cap)) {
        if (meta) meta->error = true;
        return false;
    }

    /* Counting pass validates capacity and all lowering without touching
     * out_words; only then emit into the caller's buffer. */
    eu_emit_t e;
    memset(&e, 0, sizeof e);
    e.st = &st; e.out = out_words; e.cap_words = cap_words;
    e.count = true; e.why = why; e.why_cap = why_cap;
    if (!emit_all(&e)) {
        if (meta) meta->error = true;
        return false;
    }
    uint32_t total = e.nwords;
    if (total > cap_words) {
        eu_why(why, why_cap, "output capacity exceeded");
        if (meta) meta->error = true;
        return false;
    }
    memset(&e, 0, sizeof e);
    e.st = &st; e.out = out_words; e.cap_words = cap_words;
    e.count = false; e.why = why; e.why_cap = why_cap;
    if (!emit_all(&e)) {
        if (meta) meta->error = true;
        return false;
    }
    if (out_nwords) *out_nwords = e.nwords;

    if (meta) {
        memset(meta, 0, sizeof *meta);
        meta->pixel = pixel;
        for (int i = 0; i < EU_MAX_INPUTS; i++)
            if (st.input_decl[i] || st.input_used[i]) meta->input_count++;
        for (int i = 0; i < EU_MAX_OUTPUTS; i++)
            if (st.output_decl[i] || st.output_used[i]) meta->output_count++;
        for (int i = 0; i < EU_MAX_SEMS; i++)
            if (st.sem_used[i]) meta->semantic_count++;
        for (int i = 0; i < 8; i++)
            if (st.sampler_used[i]) meta->sampler_count++;
        meta->max_sampler = st.max_sampler >= 0 ? (uint32_t)st.max_sampler + 1u : 0u;
        meta->constant_rows = st.max_const_row >= 0 ? (uint32_t)st.max_const_row + 1u : 0u;
        meta->constant_rows_used = st.max_const_used >= 0 ? (uint32_t)st.max_const_used + 1u : 0u;
        meta->temp_grfs = (uint32_t)st.temp_grf_count;
        meta->instruction_count = e.nwords / 4u;
        meta->grf_limit = 128u;
        uint32_t payload_end = pixel ? (INTELGPU_EU_EOT_GRF + 4u)
                                     : (INTELGPU_EU_EOT_GRF + (uint32_t)st.payload_mlen);
        uint32_t body_end = (uint32_t)st.next_grf;
        meta->grf_used = body_end > payload_end ? body_end : payload_end;
        meta->error = false;
    }
    return true;
}
