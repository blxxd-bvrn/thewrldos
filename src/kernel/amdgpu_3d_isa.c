/* GCN1..GCN4 instruction encoders and bounded SM3-subset compiler.
 * Pure bit packing / parsing: no GPU access.  See amdgpu_3d_isa.h. */
#include "kernel.h"
#include "amdgpu_3d_isa.h"

/* ---------------- SM3 token conventions (shader_gpu.c) ---------------- */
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

#define ISA_MAX_TEMP     32
#define ISA_MAX_INPUTS   16
#define ISA_MAX_OUTPUTS  16
#define ISA_MAX_CONST    256
#define ISA_MAX_STAGE_WORDS 16384u

static uint32_t fbits(float f) {
    union { float f; uint32_t u; } u;
    u.f = f;
    return u.u;
}
static uint32_t fbits_neg(uint32_t bits) { return bits ^ 0x80000000u; }
static int sm3_rtype(uint32_t t) {
    return (int)(((t >> 28) & 7u) | ((t >> 8) & 24u));
}
static int sm3_op(uint32_t t) { return (int)(t & 0xFFFFu); }
static int sm3_nops(uint32_t t) { return (int)((t >> 24) & 15u); }
static int sm3_idx(uint32_t t) { return (int)(t & 0x7FFu); }
static void isa_why(char *why, size_t cap, const char *msg) {
    if (why && cap) snprintf(why, cap, "%s", msg);
}

/* ---------------- pure instruction encoders ---------------- */
uint32_t amdgpu_isa_sop1(int gen, uint32_t op_si, uint32_t op_vi,
                         uint32_t sdst, uint32_t src) {
    uint32_t op = gen <= 2 ? op_si : op_vi;
    return (0x17Du << 23) | ((sdst & 0x7Fu) << 16) |
           ((op & 0xFFu) << 8) | (src & 0xFFu);
}
uint32_t amdgpu_isa_sop2(int gen, uint32_t op_si, uint32_t op_vi,
                         uint32_t sdst, uint32_t src0, uint32_t src1) {
    uint32_t op = gen <= 2 ? op_si : op_vi;
    return (2u << 30) | ((op & 0x7Fu) << 23) | ((sdst & 0x7Fu) << 16) |
           ((src1 & 0xFFu) << 8) | (src0 & 0xFFu);
}
uint32_t amdgpu_isa_sopk(int gen, uint32_t op_si, uint32_t op_vi,
                         uint32_t sdst, uint32_t imm16) {
    uint32_t op = gen <= 2 ? op_si : op_vi;
    return (0xBu << 28) | ((op & 0x1Fu) << 23) | ((sdst & 0x7Fu) << 16) |
           (imm16 & 0xFFFFu);
}
uint32_t amdgpu_isa_sopp(uint32_t op, uint32_t simm16) {
    return (0x17Fu << 23) | ((op & 0x7Fu) << 16) | (simm16 & 0xFFFFu);
}
void amdgpu_isa_vop3(int gen, uint32_t out[2], uint32_t op_si, uint32_t op_vi,
                     uint32_t vdst, uint32_t src0, uint32_t src1, uint32_t src2,
                     uint32_t mods0, uint32_t mods1, uint32_t mods2, bool sat) {
    uint32_t op = gen <= 2 ? op_si : op_vi;
    uint32_t w0 = (0x34u << 26) | (vdst & 0xFFu);
    uint32_t absbits = ((mods0 & AMDGPU_ISA_MOD_ABS) ? 1u : 0u) |
                       ((mods1 & AMDGPU_ISA_MOD_ABS) ? 2u : 0u) |
                       ((mods2 & AMDGPU_ISA_MOD_ABS) ? 4u : 0u);
    w0 |= absbits << 8;
    if (gen <= 2) {
        w0 |= (op & 0x1FFu) << 17;
        if (sat) w0 |= 1u << 11;
    } else {
        w0 |= (op & 0x3FFu) << 16;
        if (sat) w0 |= 1u << 15;
    }
    uint32_t w1 = (src0 & 0x1FFu) |
                  ((src1 & 0x1FFu) << 9) |
                  ((src2 & 0x1FFu) << 18) |
                  ((mods0 & AMDGPU_ISA_MOD_NEG) ? (1u << 29) : 0u) |
                  ((mods1 & AMDGPU_ISA_MOD_NEG) ? (1u << 30) : 0u) |
                  ((mods2 & AMDGPU_ISA_MOD_NEG) ? (1u << 31) : 0u);
    out[0] = w0;
    out[1] = w1;
}
bool amdgpu_isa_inline_const(uint32_t bits, uint32_t *code) {
    int32_t s = (int32_t)bits;
    if (s >= 0 && s <= 64) {
        if (code) *code = 128u + (uint32_t)s;
        return true;
    }
    if (s >= -16 && s <= -1) {
        if (code) *code = 192u + (uint32_t)(-s);
        return true;
    }
    static const uint32_t fp[8] = {
        0x3F000000u, 0xBF000000u, 0x3F800000u, 0xBF800000u,
        0x40000000u, 0xC0000000u, 0x40800000u, 0xC0800000u
    };
    for (uint32_t i = 0; i < 8; i++) {
        if (bits == fp[i]) {
            if (code) *code = 240u + i;
            return true;
        }
    }
    return false;
}
void amdgpu_isa_mubuf_encode(uint32_t out[2], int gen, uint32_t op_si,
                             uint32_t op_vi, uint32_t vdata, uint32_t vaddr,
                             uint32_t srsrc, uint32_t soffset, uint32_t offset,
                             bool idxen) {
    uint32_t op = gen <= 2 ? op_si : op_vi;
    out[0] = (0x38u << 26) | ((op & 0x7Fu) << 18) |
             (offset & 0xFFFu) | (idxen ? (1u << 13) : 0u);
    out[1] = (vaddr & 0xFFu) | ((vdata & 0xFFu) << 8) |
             (((srsrc >> 2) & 0x1Fu) << 16) | ((soffset & 0xFFu) << 24);
}
void amdgpu_isa_mimg_encode(uint32_t out[2], uint32_t opcode, uint32_t vdata,
                            uint32_t vaddr, uint32_t srsrc, uint32_t ssamp,
                            uint32_t dmask) {
    /* SM3 texture coordinates are normalized, so set MIMG.UNORM (bit 12). */
    out[0] = (0x3Cu << 26) | ((opcode & 0x7Fu) << 18) |
             ((opcode & 0x80u) ? 1u : 0u) | ((dmask & 0xFu) << 8) |
             (1u << 12);
    out[1] = (vaddr & 0xFFu) | ((vdata & 0xFFu) << 8) |
             (((srsrc >> 2) & 0x1Fu) << 16) |
             (((ssamp >> 2) & 0x1Fu) << 21);
}
void amdgpu_isa_exp_encode(uint32_t out[2], uint32_t tgt, uint32_t en,
                           const uint32_t src[4], bool done, bool vm) {
    out[0] = (0x3Eu << 26) | ((tgt & 0x3Fu) << 4) | (en & 0xFu) |
             (done ? (1u << 11) : 0u) | (vm ? (1u << 12) : 0u);
    out[1] = (src[0] & 0xFFu) | ((src[1] & 0xFFu) << 8) |
             ((src[2] & 0xFFu) << 16) | ((src[3] & 0xFFu) << 24);
}
uint32_t amdgpu_isa_vintrp(uint32_t op, uint32_t vdst, uint32_t vsrc,
                           uint32_t attr, uint32_t chan) {
    return (0x32u << 26) | ((vdst & 0xFFu) << 18) | ((op & 3u) << 16) |
           ((attr & 0x3Fu) << 10) | ((chan & 3u) << 8) | (vsrc & 0xFFu);
}

/* ---------------- parsed operands ---------------- */
typedef struct {
    uint8_t kind;       /* OPK_TEMP/INPUT/CONST/OUTPUT/COLOR */
    uint8_t index;
    uint8_t swz;        /* 2 bits per component */
    uint8_t negate, abs;
    int base_override;  /* VGPR base for aliased snapshot, or -1 */
} isa_op_t;
enum { OPK_TEMP, OPK_INPUT, OPK_CONST, OPK_OUTPUT, OPK_COLOR };

typedef struct {
    uint8_t kind;
    uint8_t index;
    uint8_t mask;
    bool sat;
} isa_dst_t;

typedef struct {
    isa_dst_t dst;
    isa_op_t src[3];
    uint8_t op;         /* SMO_* */
    uint8_t nsr;        /* number of source operands */
    uint8_t sampler;
    uint8_t attr;       /* TEX project/bias bits (must be 0) */
} isa_ir_t;

typedef struct {
    bool pixel;
    int gen;
    const float *viewport_consts;

    bool const_known[ISA_MAX_CONST];
    uint32_t const_bits[ISA_MAX_CONST][4];
    int max_const_row;

    bool input_decl[ISA_MAX_INPUTS], input_used[ISA_MAX_INPUTS];
    bool output_decl[ISA_MAX_OUTPUTS], output_used[ISA_MAX_OUTPUTS];
    int output_sem[ISA_MAX_OUTPUTS];     /* VS: varying semantic */
    bool output_is_pos[ISA_MAX_OUTPUTS];
    bool temp_used[ISA_MAX_TEMP];
    bool ps_input_sem_valid[ISA_MAX_INPUTS];
    int ps_input_sem[ISA_MAX_INPUTS];
    bool sampler_decl[8], sampler_used[8];
    int max_sampler;

    /* VS varying semantics sorted ascending. */
    uint8_t vs_sem[AMDGPU_ISA_MAX_SEMANTICS];
    uint32_t vs_sem_count;
    uint8_t vs_sem_param[AMDGPU_ISA_MAX_SEMANTICS]; /* sorted idx -> param */

    /* PS input linkage (sorted ascending). */
    uint8_t ps_sem[AMDGPU_ISA_MAX_SEMANTICS];
    uint32_t ps_sem_count;
    uint8_t ps_sem_vs_offset[AMDGPU_ISA_MAX_SEMANTICS];
    int ps_input_slot[ISA_MAX_INPUTS];  /* input reg index -> PS slot */

    /* VGPR allocation. */
    int input_vgpr[ISA_MAX_INPUTS];
    int temp_vgpr[ISA_MAX_TEMP];
    int output_vgpr[ISA_MAX_OUTPUTS];
    int color_vgpr;
    int scratch_base;
    int snap_base;
    int tex_addr_base;
    int tex_res_base;
    int next_vgpr;
    uint32_t vgpr_used;
    uint32_t user_sgprs;
    uint32_t sgpr_used;
    int prim_mask_sgpr;

    char *why;
    size_t why_cap;
} isa_state_t;

/* ---------------- IR parsing ---------------- */
static bool parse_src(isa_state_t *st, uint32_t t, isa_op_t *o,
                      bool tex_sampler_ok) {
    memset(o, 0, sizeof *o);
    o->base_override = -1;
    int rt = sm3_rtype(t), idx = sm3_idx(t);
    int mod = (int)((t >> 24) & 0xFu);
    if (mod == 0) { }
    else if (mod == 1) o->negate = 1;
    else if (mod == 11) o->abs = 1;
    else if (mod == 12) { o->negate = 1; o->abs = 1; }
    else { isa_why(st->why, st->why_cap, "unsupported SM3 source modifier"); return false; }
    uint8_t swz = 0;
    for (int c = 0; c < 4; c++)
        swz |= (uint8_t)(((t >> (16 + 2 * c)) & 3u) << (2 * c));
    o->swz = swz;
    switch (rt) {
    case SMR_TEMP:
        if (idx < 0 || idx >= ISA_MAX_TEMP) {
            isa_why(st->why, st->why_cap, "SM3 temp register out of range");
            return false;
        }
        o->kind = OPK_TEMP; o->index = (uint8_t)idx;
        st->temp_used[idx] = true;
        return true;
    case SMR_INPUT:
        if (idx < 0 || idx >= ISA_MAX_INPUTS) {
            isa_why(st->why, st->why_cap, "SM3 input register out of range");
            return false;
        }
        if (!st->input_decl[idx]) {
            isa_why(st->why, st->why_cap, "undeclared SM3 input");
            return false;
        }
        if (st->pixel) {
            if (!st->ps_input_sem_valid[idx]) {
                isa_why(st->why, st->why_cap, "pixel input has no semantic");
                return false;
            }
        }
        st->input_used[idx] = true;
        o->kind = OPK_INPUT; o->index = (uint8_t)idx;
        return true;
    case SMR_CONST:
        if (idx < 0 || idx >= ISA_MAX_CONST) {
            isa_why(st->why, st->why_cap, "SM3 constant row out of range");
            return false;
        }
        if (!st->const_known[idx]) {
            isa_why(st->why, st->why_cap, "unknown SM3 constant row");
            return false;
        }
        if (idx > st->max_const_row) st->max_const_row = idx;
        o->kind = OPK_CONST; o->index = (uint8_t)idx;
        return true;
    case SMR_SAMPLER:
        if (!tex_sampler_ok) {
            isa_why(st->why, st->why_cap, "unexpected SM3 sampler source");
            return false;
        }
        o->kind = OPK_CONST; /* placed by caller; never resolved as data */
        return true;
    default:
        isa_why(st->why, st->why_cap, "unsupported SM3 source register");
        return false;
    }
}
static bool parse_dst(isa_state_t *st, uint32_t t, isa_dst_t *o) {
    memset(o, 0, sizeof *o);
    int rt = sm3_rtype(t), idx = sm3_idx(t);
    o->mask = (uint8_t)((t >> 16) & 15u);
    o->sat = ((t >> 20) & 1u) != 0;
    switch (rt) {
    case SMR_TEMP:
        if (idx < 0 || idx >= ISA_MAX_TEMP) {
            isa_why(st->why, st->why_cap, "SM3 temp destination out of range");
            return false;
        }
        o->kind = OPK_TEMP; o->index = (uint8_t)idx;
        st->temp_used[idx] = true;
        return true;
    case SMR_OUTPUT:
        if (st->pixel) {
            if (idx != 0) {
                isa_why(st->why, st->why_cap, "pixel output index must be 0");
                return false;
            }
            o->kind = OPK_COLOR; o->index = 0;
            return true;
        }
        if (idx < 0 || idx >= ISA_MAX_OUTPUTS) {
            isa_why(st->why, st->why_cap, "vertex output register out of range");
            return false;
        }
        if (!st->output_decl[idx]) {
            isa_why(st->why, st->why_cap, "undeclared vertex output");
            return false;
        }
        o->kind = OPK_OUTPUT; o->index = (uint8_t)idx;
        st->output_used[idx] = true;
        return true;
    case SMR_COLOR:
        if (!st->pixel || idx != 0) {
            isa_why(st->why, st->why_cap, "invalid pixel color destination");
            return false;
        }
        o->kind = OPK_COLOR; o->index = 0;
        return true;
    default:
        isa_why(st->why, st->why_cap, "unsupported SM3 destination register");
        return false;
    }
}

static bool parse_stage(isa_state_t *st, const gpu3d_stage_t *stage) {
    const uint32_t *w = stage->words;
    uint32_t nw = stage->nwords;
    uint32_t want = st->pixel ? 0xFFFF0300u : 0xFFFE0300u;
    if (!w || nw < 3 || nw > ISA_MAX_STAGE_WORDS) {
        isa_why(st->why, st->why_cap, "malformed or oversized SM3 stream");
        return false;
    }
    if (w[0] != want || w[nw - 1] != 0xFFFFu) {
        isa_why(st->why, st->why_cap, "malformed SM3 header/terminator");
        return false;
    }
    for (int i = 0; i < ISA_MAX_INPUTS; i++) st->ps_input_sem[i] = -1;
    for (int i = 0; i < ISA_MAX_OUTPUTS; i++) st->output_sem[i] = -1;
    for (int i = 0; i < 8; i++) {
        st->sampler_decl[i] = false;
        st->sampler_used[i] = false;
    }
    st->max_sampler = -1;
    st->max_const_row = -1;

    if (stage->nconstants > ISA_MAX_CONST) {
        isa_why(st->why, st->why_cap, "SM3 constant bank too large");
        return false;
    }
    if (stage->nconstants && !stage->constants) {
        isa_why(st->why, st->why_cap, "missing SM3 constant rows");
        return false;
    }
    for (uint32_t r = 0; r < stage->nconstants; r++) {
        for (int c = 0; c < 4; c++)
            st->const_bits[r][c] = fbits(stage->constants[r][c]);
        st->const_known[r] = true;
        if ((int)r > st->max_const_row) st->max_const_row = (int)r;
    }

    /* Pass 1: declarations, DEF constants, opcode/arity validity. */
    for (uint32_t pc = 1; pc < nw - 1;) {
        uint32_t t = w[pc];
        int op = sm3_op(t), n = sm3_nops(t);
        if (op == 0xFFFF) {
            isa_why(st->why, st->why_cap, "malformed SM3 stream (early terminator)");
            return false;
        }
        if (pc + 1u + (uint32_t)n > nw - 1u) {
            isa_why(st->why, st->why_cap, "truncated SM3 token");
            return false;
        }
        if (op == SMO_DCL) {
            if (n != 2) {
                isa_why(st->why, st->why_cap, "malformed SM3 DCL");
                return false;
            }
            uint32_t usage = w[pc + 1], d = w[pc + 2];
            int rt = sm3_rtype(d), idx = sm3_idx(d);
            if (st->pixel) {
                if (rt == SMR_INPUT) {
                    if (idx < 0 || idx >= ISA_MAX_INPUTS) {
                        isa_why(st->why, st->why_cap, "pixel input out of range");
                        return false;
                    }
                    int sem = (int)((usage >> 16) & 31u);
                    if (sem < 0 || sem >= (int)AMDGPU_ISA_MAX_SEMANTICS) {
                        isa_why(st->why, st->why_cap, "pixel input semantic out of range");
                        return false;
                    }
                    if (st->ps_input_sem_valid[idx] && st->ps_input_sem[idx] != sem) {
                        isa_why(st->why, st->why_cap, "conflicting pixel input declaration");
                        return false;
                    }
                    st->ps_input_sem[idx] = sem;
                    st->ps_input_sem_valid[idx] = true;
                    st->input_decl[idx] = true;
                } else if (rt == SMR_OUTPUT || rt == SMR_COLOR) {
                    if (idx != 0) {
                        isa_why(st->why, st->why_cap, "pixel output index out of range");
                        return false;
                    }
                } else if (rt == SMR_SAMPLER) {
                    if (idx < 0 || idx >= 8) {
                        isa_why(st->why, st->why_cap, "sampler index out of range");
                        return false;
                    }
                    if ((usage & 0x78000000u) != (2u << 27)) {
                        isa_why(st->why, st->why_cap, "unsupported sampler texture type");
                        return false;
                    }
                    if (idx >= (int)AMDGPU_ISA_MAX_PS_TEXTURES) {
                        isa_why(st->why, st->why_cap, "more than two PS textures");
                        return false;
                    }
                    st->sampler_decl[idx] = true;
                } else {
                    isa_why(st->why, st->why_cap, "unsupported pixel DCL");
                    return false;
                }
            } else {
                if (rt == SMR_INPUT) {
                    if (idx < 0 || idx >= ISA_MAX_INPUTS) {
                        isa_why(st->why, st->why_cap, "vertex input out of range");
                        return false;
                    }
                    if (((int)((usage >> 16) & 31u)) != idx) {
                        isa_why(st->why, st->why_cap, "vertex input slot mismatch");
                        return false;
                    }
                    st->input_decl[idx] = true;
                } else if (rt == SMR_OUTPUT) {
                    if (idx < 0 || idx >= ISA_MAX_OUTPUTS) {
                        isa_why(st->why, st->why_cap, "vertex output out of range");
                        return false;
                    }
                    if (idx == 0) {
                        st->output_decl[0] = true;
                        st->output_is_pos[0] = true;
                    } else {
                        int sem = (int)((usage >> 16) & 31u);
                        if (sem < 0 || sem >= (int)AMDGPU_ISA_MAX_SEMANTICS) {
                            isa_why(st->why, st->why_cap, "vertex output semantic out of range");
                            return false;
                        }
                        if (st->output_sem[idx] >= 0 && st->output_sem[idx] != sem) {
                            isa_why(st->why, st->why_cap, "conflicting vertex output declaration");
                            return false;
                        }
                        st->output_sem[idx] = sem;
                        st->output_decl[idx] = true;
                    }
                } else {
                    isa_why(st->why, st->why_cap, "unsupported vertex DCL");
                    return false;
                }
            }
        } else if (op == SMO_DEF) {
            if (n != 5) {
                isa_why(st->why, st->why_cap, "malformed SM3 DEF");
                return false;
            }
            uint32_t d = w[pc + 1];
            int rt = sm3_rtype(d), idx = sm3_idx(d);
            if (rt != SMR_CONST || idx < 0 || idx >= ISA_MAX_CONST) {
                isa_why(st->why, st->why_cap, "SM3 DEF row out of range");
                return false;
            }
            for (int c = 0; c < 4; c++) st->const_bits[idx][c] = w[pc + 2 + (uint32_t)c];
            st->const_known[idx] = true;
            if (idx > st->max_const_row) st->max_const_row = idx;
        } else {
            int need = 0;
            switch (op) {
            case SMO_MOV: case SMO_RCP: case SMO_RSQ: case SMO_EXP:
            case SMO_LOG: case SMO_FRC:
                need = 2; break;
            case SMO_ADD: case SMO_SUB: case SMO_MUL: case SMO_DP3:
            case SMO_DP4: case SMO_MIN: case SMO_MAX:
                need = 3; break;
            case SMO_MAD:
                need = 4; break;
            case SMO_TEX: case SMO_TEXL:
                need = 3; break;
            case SMO_SLT: case SMO_SGE: case SMO_IFC: case SMO_ELSE:
            case SMO_ENDIF:
                isa_why(st->why, st->why_cap, "unsupported SM3 flow/compare token");
                return false;
            default:
                isa_why(st->why, st->why_cap, "unsupported SM3 token");
                return false;
            }
            if (n != need) {
                isa_why(st->why, st->why_cap, "malformed SM3 token arity");
                return false;
            }
            if ((op == SMO_TEX || op == SMO_TEXL) && ((t >> 16) & 0xFFu) != 0u) {
                isa_why(st->why, st->why_cap, "unsupported TEX project/bias control");
                return false;
            }
        }
        pc += 1u + (uint32_t)n;
    }

    /* Pass 2: validate operands, collect usage and semantic lists. */
    for (uint32_t pc = 1; pc < nw - 1;) {
        uint32_t t = w[pc];
        int op = sm3_op(t), n = sm3_nops(t);
        if (op == SMO_DCL || op == SMO_DEF) { pc += 1u + (uint32_t)n; continue; }
        isa_dst_t dst;
        if (!parse_dst(st, w[pc + 1], &dst)) return false;
        isa_op_t src[3];
        int nsr = (op == SMO_MOV || op == SMO_RCP || op == SMO_RSQ ||
                   op == SMO_EXP || op == SMO_LOG || op == SMO_FRC ||
                   op == SMO_TEX || op == SMO_TEXL) ? 1 :
                  (op == SMO_MAD ? 3 : 2);
        for (int i = 0; i < nsr; i++) {
            if (!parse_src(st, w[pc + 2 + (uint32_t)i], &src[i], false)) return false;
        }
        if (op == SMO_TEX || op == SMO_TEXL) {
            /* operands: dst, coord, sampler token */
            uint32_t stok = w[pc + 3];
            if (sm3_rtype(stok) != SMR_SAMPLER) {
                isa_why(st->why, st->why_cap, "texture instruction missing sampler");
                return false;
            }
            int slot = sm3_idx(stok);
            if (slot < 0 || slot >= (int)AMDGPU_ISA_MAX_PS_TEXTURES ||
                !st->sampler_decl[slot]) {
                isa_why(st->why, st->why_cap, "undeclared sampler slot");
                return false;
            }
            st->sampler_used[slot] = true;
            if (slot > st->max_sampler) st->max_sampler = slot;
        }
        (void)src;
        pc += 1u + (uint32_t)n;
    }

    if (!st->pixel) {
        if (!st->output_decl[0]) {
            isa_why(st->why, st->why_cap, "vertex shader missing POSITION output");
            return false;
        }
        bool sem_seen[AMDGPU_ISA_MAX_SEMANTICS];
        memset(sem_seen, 0, sizeof sem_seen);
        uint32_t cnt = 0;
        for (int i = 1; i < ISA_MAX_OUTPUTS; i++) {
            if (!st->output_decl[i]) continue;
            int sem = st->output_sem[i];
            if (sem < 0 || sem >= (int)AMDGPU_ISA_MAX_SEMANTICS) {
                isa_why(st->why, st->why_cap, "vertex output semantic missing");
                return false;
            }
            if (sem_seen[sem]) {
                isa_why(st->why, st->why_cap, "duplicate vertex output semantic");
                return false;
            }
            sem_seen[sem] = true;
        }
        for (uint32_t s = 0; s < AMDGPU_ISA_MAX_SEMANTICS; s++)
            if (sem_seen[s]) {
                st->vs_sem[cnt] = (uint8_t)s;
                st->vs_sem_param[cnt] = (uint8_t)cnt;
                cnt++;
            }
        st->vs_sem_count = cnt;
    } else {
        bool sem_seen[AMDGPU_ISA_MAX_SEMANTICS];
        memset(sem_seen, 0, sizeof sem_seen);
        for (int i = 0; i < ISA_MAX_INPUTS; i++) {
            if (!st->input_decl[i] || !st->ps_input_sem_valid[i]) continue;
            int sem = st->ps_input_sem[i];
            if (sem < 0 || sem >= (int)AMDGPU_ISA_MAX_SEMANTICS) {
                isa_why(st->why, st->why_cap, "pixel input semantic missing");
                return false;
            }
            if (sem_seen[sem]) {
                isa_why(st->why, st->why_cap, "duplicate pixel input semantic");
                return false;
            }
            sem_seen[sem] = true;
        }
        uint32_t cnt = 0;
        for (uint32_t s = 0; s < AMDGPU_ISA_MAX_SEMANTICS; s++)
            if (sem_seen[s]) st->ps_sem[cnt++] = (uint8_t)s;
        st->ps_sem_count = cnt;
    }
    return true;
}

/* ---------------- VS/PS semantic linkage ---------------- */
static bool link_stage(isa_state_t *st, const uint8_t *vs_sem, uint32_t vs_count) {
    if (!st->pixel) return true;
    if (st->ps_sem_count && (!vs_sem || !vs_count)) {
        isa_why(st->why, st->why_cap, "pixel inputs without vertex varying list");
        return false;
    }
    if (st->ps_sem_count > 32u) {
        isa_why(st->why, st->why_cap, "too many pixel inputs");
        return false;
    }
    for (uint32_t i = 0; i < st->ps_sem_count; i++) {
        int found = -1;
        for (uint32_t k = 0; k < vs_count; k++) {
            if (vs_sem[k] == st->ps_sem[i]) { found = (int)k; break; }
        }
        if (found < 0) {
            isa_why(st->why, st->why_cap, "pixel input not produced by vertex shader");
            return false;
        }
        if (found > 31) {
            isa_why(st->why, st->why_cap, "vertex parameter slot out of range");
            return false;
        }
        st->ps_sem_vs_offset[i] = (uint8_t)found;
    }
    for (int i = 0; i < ISA_MAX_INPUTS; i++) st->ps_input_slot[i] = -1;
    for (int i = 0; i < ISA_MAX_INPUTS; i++) {
        if (!st->input_decl[i] || !st->ps_input_sem_valid[i]) continue;
        int sem = st->ps_input_sem[i];
        for (uint32_t k = 0; k < st->ps_sem_count; k++)
            if (st->ps_sem[k] == sem) { st->ps_input_slot[i] = (int)k; break; }
        if (st->ps_input_slot[i] < 0) {
            isa_why(st->why, st->why_cap, "pixel input slot mapping failed");
            return false;
        }
    }
    return true;
}

/* ---------------- VGPR / SGPR allocation ---------------- */
static int align4(int v) { return (v + 3) & ~3; }
static bool plan_stage(isa_state_t *st) {
    for (int i = 0; i < ISA_MAX_INPUTS; i++) st->input_vgpr[i] = -1;
    for (int i = 0; i < ISA_MAX_TEMP; i++) st->temp_vgpr[i] = -1;
    for (int i = 0; i < ISA_MAX_OUTPUTS; i++) st->output_vgpr[i] = -1;
    st->color_vgpr = -1;

    int next = 2; /* v0/v1 reserved for hardware VS/PS parameters */
    for (int i = 0; i < ISA_MAX_INPUTS; i++) {
        if (!st->input_decl[i] && !st->input_used[i]) continue;
        st->input_vgpr[i] = next;
        next += 4;
    }
    for (int i = 0; i < ISA_MAX_TEMP; i++) if (st->temp_used[i]) {
        st->temp_vgpr[i] = next;
        next += 4;
    }
    if (!st->pixel) {
        for (int i = 0; i < ISA_MAX_OUTPUTS; i++) {
            if (!st->output_decl[i] && !st->output_used[i]) continue;
            st->output_vgpr[i] = next;
            next += 4;
        }
    } else {
        st->color_vgpr = next;
        next += 4;
    }
    next = align4(next);
    st->scratch_base = next; next += 4;  /* scratch0..3 scalar literals/dot */
    st->snap_base = next;    next += 4;  /* aliasing snapshot vec4 */
    st->tex_addr_base = next; next += 4; /* MIMG vaddr */
    st->tex_res_base = next;  next += 4; /* MIMG vdata */
    st->next_vgpr = next;
    st->vgpr_used = (uint32_t)align4(next);
    if (st->vgpr_used > 256u) {
        isa_why(st->why, st->why_cap, "VGPR budget exceeded");
        return false;
    }

    if (!st->pixel) {
        st->user_sgprs = 4u; /* s0..s3 vertex buffer V# */
        st->prim_mask_sgpr = -1;
        st->sgpr_used = 8u;
    } else {
        uint32_t ntex = st->max_sampler >= 0 ? (uint32_t)st->max_sampler + 1u : 0u;
        if (ntex > AMDGPU_ISA_MAX_PS_TEXTURES) {
            isa_why(st->why, st->why_cap, "PS texture count exceeds SGPR budget");
            return false;
        }
        st->user_sgprs = 12u * ntex + 4u;
        st->prim_mask_sgpr = (int)st->user_sgprs;
        uint32_t total = st->user_sgprs + 2u;
        total = (total + 7u) & ~7u;
        if (total < 8u) total = 8u;
        if (total > 104u) {
            isa_why(st->why, st->why_cap, "SGPR budget exceeded");
            return false;
        }
        st->sgpr_used = total;
    }
    return true;
}

/* ---------------- emitter ---------------- */
typedef struct {
    isa_state_t *st;
    bool count;
    uint32_t *out;
    uint32_t cap_words;
    uint32_t nwords;
    bool failed;
} isa_emit_t;

static void emit_word(isa_emit_t *e, uint32_t w) {
    if (e->failed) return;
    if (e->count) { e->nwords++; return; }
    if (e->nwords >= e->cap_words) {
        e->failed = true;
        isa_why(e->st->why, e->st->why_cap, "output capacity exceeded");
        return;
    }
    e->out[e->nwords++] = w;
}
static void emit_words(isa_emit_t *e, const uint32_t *w, uint32_t n) {
    for (uint32_t i = 0; i < n; i++) emit_word(e, w[i]);
}
static void emit_fail(isa_emit_t *e, const char *msg) {
    if (!e->failed) {
        e->failed = true;
        isa_why(e->st->why, e->st->why_cap, msg);
    }
}

/* Opcode pairs. */
#define OP_MOV_SI 0x181u
#define OP_MOV_VI 0x141u
#define OP_FRC_SI 0x1A0u
#define OP_FRC_VI 0x15Bu
#define OP_EXP_SI 0x1A5u
#define OP_EXP_VI 0x160u
#define OP_LOG_SI 0x1A7u
#define OP_LOG_VI 0x161u
#define OP_RCP_SI 0x1AAu
#define OP_RCP_VI 0x162u
#define OP_RSQ_SI 0x1AEu
#define OP_RSQ_VI 0x164u
#define OP_ADD_SI 0x103u
#define OP_ADD_VI 0x101u
#define OP_SUB_SI 0x104u
#define OP_SUB_VI 0x102u
#define OP_MUL_SI 0x108u
#define OP_MUL_VI 0x105u
#define OP_MIN_SI 0x10Fu
#define OP_MIN_VI 0x10Au
#define OP_MAX_SI 0x110u
#define OP_MAX_VI 0x10Bu
#define OP_MAD_SI 0x141u
#define OP_MAD_VI 0x1C1u

typedef struct { uint32_t src, mods; } res_src_t;

static void emit_vop3(isa_emit_t *e, uint32_t op_si, uint32_t op_vi,
                      uint32_t vdst, res_src_t s0, res_src_t s1, res_src_t s2,
                      bool sat) {
    uint32_t w[2];
    amdgpu_isa_vop3(e->st->gen, w, op_si, op_vi, vdst, s0.src, s1.src, s2.src,
                    s0.mods, s1.mods, s2.mods, sat);
    emit_words(e, w, 2);
}
static void emit_vop3_imm(isa_emit_t *e, uint32_t op_si, uint32_t op_vi,
                          uint32_t vdst, uint32_t bits,
                          res_src_t s1, res_src_t s2, bool sat) {
    uint32_t code = 0;
    if (amdgpu_isa_inline_const(bits, &code)) {
        res_src_t s0 = { code, 0 };
        emit_vop3(e, op_si, op_vi, vdst, s0, s1, s2, sat);
    } else {
        res_src_t s0 = { AMDGPU_ISA_SRC_LITERAL, 0 };
        emit_vop3(e, op_si, op_vi, vdst, s0, s1, s2, sat);
        emit_word(e, bits);
    }
}
static void emit_mov_imm(isa_emit_t *e, int vdst, uint32_t bits) {
    res_src_t z = { 0, 0 };
    emit_vop3_imm(e, OP_MOV_SI, OP_MOV_VI, (uint32_t)vdst, bits, z, z, false);
}
static void emit_mov_vgpr(isa_emit_t *e, int vdst, int vsrc, bool sat) {
    res_src_t s0 = { AMDGPU_ISA_SRC_VGPR(vsrc), 0 }, z = { 0, 0 };
    emit_vop3(e, OP_MOV_SI, OP_MOV_VI, (uint32_t)vdst, s0, z, z, sat);
}
static int src_block_base(const isa_state_t *st, const isa_op_t *o) {
    if (o->base_override >= 0) return o->base_override;
    switch (o->kind) {
    case OPK_TEMP: return st->temp_vgpr[o->index];
    case OPK_INPUT: return st->input_vgpr[o->index];
    default: return -1;
    }
}
static uint8_t src_swz(const isa_op_t *o, int c) {
    return (uint8_t)((o->swz >> (2 * c)) & 3u);
}
/* Resolve one source component.  Constant values are folded and, if not
 * inline-encodable, materialized into the instruction-private scratch VGPR. */
static bool resolve_src(isa_emit_t *e, const isa_op_t *o, int comp,
                        int scratch_slot, res_src_t *out) {
    isa_state_t *st = e->st;
    memset(out, 0, sizeof *out);
    int sc = src_swz(o, comp);
    if (o->kind == OPK_CONST) {
        uint32_t bits = st->const_bits[o->index][sc];
        if (o->abs) bits &= 0x7FFFFFFFu;
        if (o->negate) bits = fbits_neg(bits);
        uint32_t code = 0;
        if (amdgpu_isa_inline_const(bits, &code)) {
            out->src = code;
            out->mods = 0;
            return true;
        }
        int sv = st->scratch_base + scratch_slot;
        emit_mov_imm(e, sv, bits);
        out->src = AMDGPU_ISA_SRC_VGPR(sv);
        out->mods = 0;
        return !e->failed;
    }
    int base = src_block_base(st, o);
    if (base < 0 || base + sc > 255) {
        emit_fail(e, "unmapped SM3 source register");
        return false;
    }
    out->src = AMDGPU_ISA_SRC_VGPR(base + sc);
    out->mods = (o->abs ? AMDGPU_ISA_MOD_ABS : 0u) |
                (o->negate ? AMDGPU_ISA_MOD_NEG : 0u);
    return true;
}
static int dst_block_base(const isa_state_t *st, const isa_dst_t *d) {
    if (d->kind == OPK_TEMP) return st->temp_vgpr[d->index];
    if (d->kind == OPK_OUTPUT) return st->output_vgpr[d->index];
    if (d->kind == OPK_COLOR) return st->color_vgpr;
    return -1;
}

static void emit_zero_block(isa_emit_t *e, int base) {
    for (int c = 0; c < 4; c++) emit_mov_imm(e, base + c, 0u);
}
static void emit_copy_block(isa_emit_t *e, int dst, int src) {
    for (int c = 0; c < 4; c++) emit_mov_vgpr(e, dst + c, src + c, false);
}

static bool lower_simple(isa_emit_t *e, const isa_ir_t *ir) {
    isa_state_t *st = e->st;
    int dbase = dst_block_base(st, &ir->dst);
    if (dbase < 0) { emit_fail(e, "unmapped SM3 destination"); return false; }
    if (!ir->dst.mask) return true;

    /* Snapshot a same-temporary source block so component moves/swizzles
     * cannot clobber values not yet read. */
    for (int i = 0; i < ir->nsr; i++) {
        if (ir->dst.kind == OPK_TEMP && ir->src[i].kind == OPK_TEMP &&
            ir->src[i].index == ir->dst.index) {
            emit_copy_block(e, st->snap_base, dbase);
            break;
        }
    }
    isa_op_t src[3];
    for (int i = 0; i < 3; i++) src[i] = ir->src[i];
    for (int i = 0; i < ir->nsr; i++) {
        if (ir->dst.kind == OPK_TEMP && src[i].kind == OPK_TEMP &&
            src[i].index == ir->dst.index)
            src[i].base_override = st->snap_base;
    }

    uint32_t op_si = 0, op_vi = 0;
    switch (ir->op) {
    case SMO_MOV: op_si = OP_MOV_SI; op_vi = OP_MOV_VI; break;
    case SMO_ADD: op_si = OP_ADD_SI; op_vi = OP_ADD_VI; break;
    case SMO_SUB: op_si = OP_SUB_SI; op_vi = OP_SUB_VI; break;
    case SMO_MUL: op_si = OP_MUL_SI; op_vi = OP_MUL_VI; break;
    case SMO_MIN: op_si = OP_MIN_SI; op_vi = OP_MIN_VI; break;
    case SMO_MAX: op_si = OP_MAX_SI; op_vi = OP_MAX_VI; break;
    case SMO_MAD: op_si = OP_MAD_SI; op_vi = OP_MAD_VI; break;
    case SMO_RCP: op_si = OP_RCP_SI; op_vi = OP_RCP_VI; break;
    case SMO_RSQ: op_si = OP_RSQ_SI; op_vi = OP_RSQ_VI; break;
    case SMO_EXP: op_si = OP_EXP_SI; op_vi = OP_EXP_VI; break;
    case SMO_LOG: op_si = OP_LOG_SI; op_vi = OP_LOG_VI; break;
    case SMO_FRC: op_si = OP_FRC_SI; op_vi = OP_FRC_VI; break;
    default: emit_fail(e, "unsupported IR opcode"); return false;
    }

    if (ir->op == SMO_DP3 || ir->op == SMO_DP4) {
        int n = ir->op == SMO_DP3 ? 3 : 4;
        int acc = st->scratch_base + 3;
        res_src_t a, b;
        if (!resolve_src(e, &src[0], 0, 0, &a) || !resolve_src(e, &src[1], 0, 1, &b))
            return false;
        emit_vop3(e, OP_MUL_SI, OP_MUL_VI, (uint32_t)acc, a, b, (res_src_t){0,0}, false);
        for (int c = 1; c < n; c++) {
            if (!resolve_src(e, &src[0], c, 0, &a) || !resolve_src(e, &src[1], c, 1, &b))
                return false;
            res_src_t accs = { AMDGPU_ISA_SRC_VGPR(acc), 0 };
            emit_vop3(e, OP_MAD_SI, OP_MAD_VI, (uint32_t)acc, a, b, accs, false);
        }
        for (int d = 0; d < 4; d++) if (ir->dst.mask & (1u << d))
            emit_mov_vgpr(e, dbase + d, acc, ir->dst.sat);
        return !e->failed;
    }

    for (int d = 0; d < 4; d++) {
        if (!(ir->dst.mask & (1u << d))) continue;
        res_src_t a, b, c;
        memset(&a, 0, sizeof a); memset(&b, 0, sizeof b); memset(&c, 0, sizeof c);
        if (ir->nsr >= 1 && !resolve_src(e, &src[0], d, 0, &a)) return false;
        if (ir->nsr >= 2 && !resolve_src(e, &src[1], d, 1, &b)) return false;
        if (ir->nsr >= 3 && !resolve_src(e, &src[2], d, 2, &c)) return false;
        emit_vop3(e, op_si, op_vi, (uint32_t)(dbase + d), a, b, c, ir->dst.sat);
        if (e->failed) return false;
    }
    return true;
}

static bool lower_tex(isa_emit_t *e, const isa_ir_t *ir, bool explicit_lod) {
    isa_state_t *st = e->st;
    int dbase = dst_block_base(st, &ir->dst);
    if (dbase < 0) { emit_fail(e, "unmapped TEX destination"); return false; }
    const isa_op_t *coord = &ir->src[0];
    /* Move swizzled coordinate components into consecutive address VGPRs:
     * SAMPLE: [U,V]; SAMPLE_L: [U,V,LOD]. */
    res_src_t t, z = { 0, 0 };
    if (!resolve_src(e, coord, 0, 0, &t)) return false;
    emit_vop3(e, OP_MOV_SI, OP_MOV_VI, (uint32_t)st->tex_addr_base, t, z, z, false);
    if (!resolve_src(e, coord, 1, 1, &t)) return false;
    emit_vop3(e, OP_MOV_SI, OP_MOV_VI, (uint32_t)(st->tex_addr_base + 1), t, z, z, false);
    if (explicit_lod) {
        if (!resolve_src(e, coord, 3, 2, &t)) return false;
        emit_vop3(e, OP_MOV_SI, OP_MOV_VI, (uint32_t)(st->tex_addr_base + 2), t, z, z, false);
    }
    if (e->failed) return false;
    uint32_t srsrc = 12u * (uint32_t)ir->sampler;
    uint32_t ssamp = srsrc + 8u;
    uint32_t w[2];
    amdgpu_isa_mimg_encode(w, explicit_lod ? 0x24u : 0x20u,
                            (uint32_t)st->tex_res_base,
                            (uint32_t)st->tex_addr_base,
                            srsrc, ssamp, 0xFu);
    emit_words(e, w, 2);
    emit_word(e, amdgpu_isa_sopp(AMDGPU_SOPP_WAITCNT, 0));
    for (int d = 0; d < 4; d++) if (ir->dst.mask & (1u << d))
        emit_mov_vgpr(e, dbase + d, st->tex_res_base + d, ir->dst.sat);
    return !e->failed;
}

static bool decode_and_lower(isa_emit_t *e, uint32_t token, const uint32_t *args,
                             uint32_t nw_remaining) {
    (void)nw_remaining;
    isa_state_t *st = e->st;
    int op = sm3_op(token);
    if (op == SMO_DCL || op == SMO_DEF) return true;
    isa_ir_t ir;
    memset(&ir, 0, sizeof ir);
    ir.op = (uint8_t)op;
    uint32_t d = args[0];
    int rt = sm3_rtype(d), idx = sm3_idx(d);
    ir.dst.mask = (uint8_t)((d >> 16) & 15u);
    ir.dst.sat = ((d >> 20) & 1u) != 0;
    if (rt == SMR_TEMP) { ir.dst.kind = OPK_TEMP; ir.dst.index = (uint8_t)idx; }
    else if (rt == SMR_OUTPUT && !st->pixel) { ir.dst.kind = OPK_OUTPUT; ir.dst.index = (uint8_t)idx; }
    else if (rt == SMR_COLOR || (rt == SMR_OUTPUT && st->pixel)) { ir.dst.kind = OPK_COLOR; ir.dst.index = 0; }
    else { emit_fail(e, "unmapped SM3 destination kind"); return false; }

    int nsr = (op == SMO_MOV || op == SMO_RCP || op == SMO_RSQ ||
               op == SMO_EXP || op == SMO_LOG || op == SMO_FRC) ? 1 :
              (op == SMO_MAD ? 3 : 2);
    if (op == SMO_TEX || op == SMO_TEXL) nsr = 1;
    ir.nsr = (uint8_t)nsr;
    for (int i = 0; i < nsr; i++) {
        if (!parse_src(st, args[1 + (uint32_t)i], &ir.src[i], false)) {
            emit_fail(e, "SM3 source parse failed");
            return false;
        }
    }
    if (op == SMO_TEX || op == SMO_TEXL) {
        uint32_t stok = args[2];
        ir.sampler = (uint8_t)sm3_idx(stok);
        return lower_tex(e, &ir, op == SMO_TEXL);
    }
    if (op == SMO_DP3 || op == SMO_DP4) {
        return lower_simple(e, &ir);
    }
    return lower_simple(e, &ir);
}

static bool emit_all(isa_emit_t *e, const gpu3d_stage_t *stage) {
    isa_state_t *st = e->st;
    const uint32_t *w = stage->words;
    uint32_t nw = stage->nwords;

    if (!st->pixel) {
        /* Vertex input fetch: one V# in s0..s3, stride = input_slots*16 is
         * supplied by the backend.  Slot k lives at byte offset k*16. */
        for (int i = 0; i < ISA_MAX_INPUTS; i++) {
            if (!st->input_decl[i] && !st->input_used[i]) continue;
            int dst = st->input_vgpr[i];
            if (dst < 0 || dst > 251) { emit_fail(e, "VS input VGPR unmapped"); return false; }
            uint32_t mw[2];
            amdgpu_isa_mubuf_encode(mw, st->gen, 0x0Eu, 0x17u,
                                    (uint32_t)dst, 0u /* v0 */, 0u /* s0 */,
                                    0x80u /* soffset = inline 0 */,
                                    (uint32_t)i * 16u, true);
            emit_words(e, mw, 2);
        }
        emit_word(e, amdgpu_isa_sopp(AMDGPU_SOPP_WAITCNT, 0));
    } else {
        /* M0 = primitive mask SGPR (contains LDS parameter cache offset). */
        emit_word(e, amdgpu_isa_sop1(st->gen, AMDGPU_SOP1_MOV_SI, AMDGPU_SOP1_MOV_VI,
                                     AMDGPU_SGPR_M0,
                                     AMDGPU_ISA_SRC_SGPR(st->prim_mask_sgpr)));
    }

    /* Deterministic zero initialisation of temporaries and outputs. */
    for (int i = 0; i < ISA_MAX_TEMP; i++) if (st->temp_used[i] && st->temp_vgpr[i] >= 0)
        emit_zero_block(e, st->temp_vgpr[i]);
    if (!st->pixel) {
        for (int i = 0; i < ISA_MAX_OUTPUTS; i++)
            if ((st->output_decl[i] || st->output_used[i]) && st->output_vgpr[i] >= 0)
                emit_zero_block(e, st->output_vgpr[i]);
    } else {
        if (st->color_vgpr >= 0) emit_zero_block(e, st->color_vgpr);
        /* Interpolate each pixel input semantic into its VGPR block. */
        for (int i = 0; i < ISA_MAX_INPUTS; i++) {
            if ((!st->input_decl[i] && !st->input_used[i]) || st->input_vgpr[i] < 0)
                continue;
            int slot = st->ps_input_slot[i];
            if (slot < 0) { emit_fail(e, "PS input slot unmapped"); return false; }
            int base = st->input_vgpr[i];
            for (int c = 0; c < 4; c++) {
                /* P1: D = P10 * I + P0 ; P2: D = P20 * J + D */
                emit_word(e, amdgpu_isa_vintrp(0, (uint32_t)(base + c), 0u /* v0 */,
                                               (uint32_t)slot, (uint32_t)c));
                emit_word(e, amdgpu_isa_vintrp(1, (uint32_t)(base + c), 1u /* v1 */,
                                               (uint32_t)slot, (uint32_t)c));
            }
        }
    }
    if (e->failed) return false;

    for (uint32_t pc = 1; pc < nw - 1;) {
        uint32_t t = w[pc];
        int op = sm3_op(t), n = sm3_nops(t);
        if (op == 0xFFFF) break;
        if (op != SMO_DCL && op != SMO_DEF) {
            if (!decode_and_lower(e, t, &w[pc + 1], n)) return false;
        }
        pc += 1u + (uint32_t)n;
    }
    if (e->failed) return false;

    if (!st->pixel) {
        /* Half-pixel undo for the D3D10-style rasterizer (cancels the legacy
         * SVGA3D pixel-centre compensation embedded by shader_gpu): X += W/vw,
         * Y -= W/vh. */
        int pos = st->output_vgpr[0];
        uint32_t inv_w = st->viewport_consts ? fbits(st->viewport_consts[0]) : 0u;
        uint32_t inv_h = st->viewport_consts ? fbits_neg(fbits(st->viewport_consts[1])) : 0u;
        int tmp = st->scratch_base;
        res_src_t wsrc = { AMDGPU_ISA_SRC_VGPR(pos + 3), 0 };
        res_src_t xsrc = { AMDGPU_ISA_SRC_VGPR(pos + 0), 0 };
        res_src_t ysrc = { AMDGPU_ISA_SRC_VGPR(pos + 1), 0 };
        res_src_t z = { 0, 0 };
        res_src_t tmps = { AMDGPU_ISA_SRC_VGPR(tmp), 0 };
        for (int pass = 0; pass < 2; pass++) {
            uint32_t imm = pass == 0 ? inv_w : inv_h;
            uint32_t code = 0, wv[2];
            if (amdgpu_isa_inline_const(imm, &code)) {
                res_src_t s1 = { code, 0 };
                amdgpu_isa_vop3(st->gen, wv, OP_MUL_SI, OP_MUL_VI, (uint32_t)tmp,
                                wsrc.src, s1.src, 0, 0, 0, 0, false);
                emit_words(e, wv, 2);
            } else {
                res_src_t s1 = { AMDGPU_ISA_SRC_LITERAL, 0 };
                amdgpu_isa_vop3(st->gen, wv, OP_MUL_SI, OP_MUL_VI, (uint32_t)tmp,
                                wsrc.src, s1.src, 0, 0, 0, 0, false);
                emit_words(e, wv, 2);
                emit_word(e, imm);
            }
            emit_vop3(e, OP_ADD_SI, OP_ADD_VI,
                      (uint32_t)(pos + (pass == 0 ? 0 : 1)),
                      pass == 0 ? xsrc : ysrc, tmps, z, false);
        }

        /* Export parameter varyings first (done=0), then POS0 last (done=1). */
        for (uint32_t k = 0; k < st->vs_sem_count; k++) {
            uint8_t sem = st->vs_sem[k];
            int out_idx = -1;
            for (int i = 1; i < ISA_MAX_OUTPUTS; i++)
                if (st->output_decl[i] && st->output_sem[i] == (int)sem) { out_idx = i; break; }
            if (out_idx < 0) { emit_fail(e, "VS varying output missing"); return false; }
            int b = st->output_vgpr[out_idx];
            if (b < 0 || b > 252) { emit_fail(e, "VS output VGPR unmapped"); return false; }
            uint32_t src[4] = { (uint32_t)b, (uint32_t)(b + 1),
                                (uint32_t)(b + 2), (uint32_t)(b + 3) };
            uint32_t ew[2];
            amdgpu_isa_exp_encode(ew, 32u + k, 0xFu, src, false, false);
            emit_words(e, ew, 2);
        }
        {
            if (pos < 0 || pos > 252) { emit_fail(e, "VS position VGPR unmapped"); return false; }
            uint32_t src[4] = { (uint32_t)pos, (uint32_t)(pos + 1),
                                (uint32_t)(pos + 2), (uint32_t)(pos + 3) };
            uint32_t ew[2];
            amdgpu_isa_exp_encode(ew, 12u /* POS0 */, 0xFu, src, true, false);
            emit_words(e, ew, 2);
        }
    } else {
        int cb = st->color_vgpr;
        uint32_t src[4] = { (uint32_t)cb, (uint32_t)(cb + 1),
                            (uint32_t)(cb + 2), (uint32_t)(cb + 3) };
        uint32_t ew[2];
        amdgpu_isa_exp_encode(ew, 0u /* MRT0 */, 0xFu, src, true, false);
        emit_words(e, ew, 2);
    }
    emit_word(e, amdgpu_isa_sopp(AMDGPU_SOPP_ENDPGM, 0));
    return !e->failed;
}

bool amdgpu_isa_compile(const gpu3d_stage_t *stage, bool pixel, int gen,
                        const float *viewport_consts,
                        const uint8_t *vs_semantics, uint32_t vs_sem_count,
                        uint32_t out_words[], uint32_t cap_words,
                        uint32_t *out_nwords, amdgpu_isa_meta_t *meta,
                        char *why, size_t why_cap) {
    if (why && why_cap) why[0] = 0;
    if (out_nwords) *out_nwords = 0;
    if (meta) { memset(meta, 0, sizeof *meta); meta->pixel = pixel; }
    if (!stage || !stage->words) {
        isa_why(why, why_cap, "null SM3 stage");
        if (meta) meta->error = true;
        return false;
    }
    if (!out_words || !cap_words) {
        isa_why(why, why_cap, "output capacity is zero");
        if (meta) meta->error = true;
        return false;
    }
    if (gen < 1 || gen > 4) {
        isa_why(why, why_cap, "generation out of GCN1..GCN4");
        if (meta) meta->error = true;
        return false;
    }
    isa_state_t st;
    memset(&st, 0, sizeof st);
    st.pixel = pixel;
    st.gen = gen;
    st.viewport_consts = viewport_consts;
    st.why = why;
    st.why_cap = why_cap;
    for (int i = 0; i < ISA_MAX_OUTPUTS; i++) {
        st.output_sem[i] = -1;
        st.output_is_pos[i] = false;
    }
    if (!parse_stage(&st, stage) || !link_stage(&st, vs_semantics, vs_sem_count) ||
        !plan_stage(&st)) {
        if (meta) meta->error = true;
        return false;
    }

    isa_emit_t e;
    memset(&e, 0, sizeof e);
    e.st = &st; e.count = true; e.out = out_words; e.cap_words = cap_words;
    if (!emit_all(&e, stage)) {
        if (meta) meta->error = true;
        return false;
    }
    uint32_t total = e.nwords;
    if (total == 0 || total > cap_words) {
        isa_why(why, why_cap, "output capacity exceeded");
        if (meta) meta->error = true;
        return false;
    }
    memset(&e, 0, sizeof e);
    e.st = &st; e.count = false; e.out = out_words; e.cap_words = cap_words;
    if (!emit_all(&e, stage)) {
        if (meta) meta->error = true;
        return false;
    }
    if (out_nwords) *out_nwords = e.nwords;

    if (meta) {
        memset(meta, 0, sizeof *meta);
        meta->pixel = pixel;
        meta->vgpr_used = st.vgpr_used;
        meta->vgpr_limit = 256u;
        meta->sgpr_used = st.sgpr_used;
        meta->user_sgprs = st.user_sgprs;
        meta->instruction_count = e.nwords;
        meta->max_texture = st.max_sampler >= 0 ? (uint32_t)st.max_sampler + 1u : 0u;
        for (int i = 0; i < ISA_MAX_INPUTS; i++)
            if (st.input_decl[i] || st.input_used[i]) meta->input_count++;
        for (int i = 0; i < ISA_MAX_OUTPUTS; i++)
            if (st.output_decl[i] || st.output_used[i]) meta->output_count++;
        for (int i = 0; i < ISA_MAX_TEMP; i++) if (st.temp_used[i]) meta->temp_count++;
        for (int i = 0; i < 8; i++) if (st.sampler_used[i]) meta->sampler_count++;
        if (!pixel) {
            meta->vs_varying_count = st.vs_sem_count;
            for (uint32_t i = 0; i < st.vs_sem_count; i++)
                meta->vs_varying_semantics[i] = st.vs_sem[i];
        } else {
            meta->ps_num_interp = st.ps_sem_count;
            meta->ps_varying_count = st.ps_sem_count;
            for (uint32_t i = 0; i < st.ps_sem_count; i++) {
                meta->ps_varying_semantics[i] = st.ps_sem[i];
                meta->ps_varying_offsets[i] = st.ps_sem_vs_offset[i];
            }
        }
        meta->error = false;
    }
    return true;
}
