/* VirtIO GPU virgl 3D backend. This is a bounded Gallium/virgl command encoder:
 * it translates the shader_gpu/WRLD 3D legacy SM3 subset to TGSI text, creates
 * per-draw resources/state objects, submits one virgl command buffer and
 * copies the rendered colour/depth back through the virtio-gpu backing store.
 * The host (virglrenderer) executes the commands on the host GPU. Unsupported
 * SM3 operations/state fail this draw and leave the CPU buffers untouched so
 * gpu3d's caller can retry on the CPU renderer. */
#include "kernel.h"
#include "gpu3d.h"
#include "virtgpu.h"

#define VCMD_BYTES 65536
#define VIRGL_OBJ_BLEND 1
#define VIRGL_OBJ_RASTERIZER 2
#define VIRGL_OBJ_DSA 3
#define VIRGL_OBJ_SHADER 4
#define VIRGL_OBJ_VERTEX_ELEMENTS 5
#define VIRGL_OBJ_SAMPLER_VIEW 6
#define VIRGL_OBJ_SAMPLER_STATE 7
#define VIRGL_OBJ_SURFACE 8
#define VIRGL_CCMD_CREATE_OBJECT 1
#define VIRGL_CCMD_BIND_OBJECT 2
#define VIRGL_CCMD_DESTROY_OBJECT 3
#define VIRGL_CCMD_SET_VIEWPORT_STATE 4
#define VIRGL_CCMD_SET_FRAMEBUFFER_STATE 5
#define VIRGL_CCMD_SET_VERTEX_BUFFERS 6
#define VIRGL_CCMD_DRAW_VBO 8
#define VIRGL_CCMD_SET_SAMPLER_VIEWS 10
#define VIRGL_CCMD_SET_INDEX_BUFFER 11
#define VIRGL_CCMD_SET_CONSTANT_BUFFER 12
#define VIRGL_CCMD_BIND_SAMPLER_STATES 18
#define VIRGL_CCMD_BIND_SHADER 31
#define VIRGL_PIPE_BUFFER 0
#define VIRGL_PIPE_TEXTURE_2D 2
#define VIRGL_BIND_DEPTH_STENCIL 1
#define VIRGL_BIND_RENDER_TARGET 2
#define VIRGL_BIND_SAMPLER_VIEW 8
#define VIRGL_BIND_VERTEX_BUFFER 16
#define VIRGL_BIND_INDEX_BUFFER 32
#define VIRGL_FORMAT_B8G8R8A8_UNORM 1
#define VIRGL_FORMAT_Z32_FLOAT 18
#define VIRGL_FORMAT_R32G32B32A32_FLOAT 31
#define VIRGL_FORMAT_R8G8B8A8_UNORM 67
#define VIRGL_SHADER_VERTEX 0
#define VIRGL_SHADER_FRAGMENT 1
#define VIRGL_PRIM_TRIANGLES 4
#define VIRGL_PRIM_TRIANGLE_STRIP 5
#define VIRGL_PIPE_FUNC_NEVER 0
#define VIRGL_PIPE_FUNC_ALWAYS 7
#define VIRGL_MAX_TEMPS 64
#define VIRGL_MAX_SM3_REGS 32
#define VIRGL_MAX_CONST 256

/* SM3 token register types used by shader_gpu.c. */
enum { SMR_TEMP = 0, SMR_INPUT = 1, SMR_CONST = 2, SMR_OUTPUT = 6, SMR_COLOR = 8, SMR_SAMPLER = 10 };
/* SM3 opcodes emitted by shader_gpu.c (and the fixed r3d shaders). */
enum { SMO_MOV = 1, SMO_ADD = 2, SMO_SUB = 3, SMO_MAD = 4, SMO_MUL = 5, SMO_RCP = 6, SMO_RSQ = 7,
       SMO_DP3 = 8, SMO_DP4 = 9, SMO_MIN = 10, SMO_MAX = 11, SMO_SLT = 12, SMO_SGE = 13,
       SMO_EXP = 14, SMO_LOG = 15, SMO_FRC = 19, SMO_DCL = 31, SMO_IFC = 41, SMO_ELSE = 42,
       SMO_ENDIF = 43, SMO_TEX = 66, SMO_DEF = 81, SMO_TEXL = 95 };

typedef struct { uint32_t *w; int n, cap; bool bad; } vcmd_t;
typedef struct { char *s; int n, cap; bool bad; } str_t;

static uint32_t fbits(float f) { union { float f; uint32_t u; } u = { f }; return u.u; }
static void cmd_dw(vcmd_t *b, uint32_t v) { if (b->n >= b->cap) { b->bad = true; return; } b->w[b->n++] = v; }
static void cmd_bytes(vcmd_t *b, const void *p, uint32_t bytes) {
    const uint8_t *s = p; for (uint32_t i = 0; i + 4 <= bytes; i += 4) { uint32_t v; memcpy(&v, s + i, 4); cmd_dw(b, v); }
}
static void cmd_hdr(vcmd_t *b, int cmd, int obj, int len) { cmd_dw(b, (uint32_t)cmd | ((uint32_t)obj << 8) | ((uint32_t)len << 16)); }
static void cmd_f(vcmd_t *b, float f) { cmd_dw(b, fbits(f)); }
static void cmd_bind(vcmd_t *b, int obj, uint32_t handle) { cmd_hdr(b, VIRGL_CCMD_BIND_OBJECT, obj, 1); cmd_dw(b, handle); }
static void cmd_destroy(vcmd_t *b, int obj, uint32_t handle) { cmd_hdr(b, VIRGL_CCMD_DESTROY_OBJECT, obj, 1); cmd_dw(b, handle); }

static void str_put(str_t *t, const char *s) {
    int l = (int)strlen(s);
    if (t->n + l + 1 > t->cap) { t->bad = true; return; }
    memcpy(t->s + t->n, s, (size_t)l); t->n += l; t->s[t->n] = 0;
}
static void str_fmt(str_t *t, const char *fmt, ...) {
    if (t->bad) return;
    va_list ap; va_start(ap, fmt);
    int left = t->cap - t->n, r = vsnprintf(t->s + t->n, (size_t)left, fmt, ap);
    va_end(ap);
    if (r < 0 || r >= left) { t->bad = true; return; }
    t->n += r;
}

static uint8_t *cmdbuf;
static uint8_t *vs_const_mem, *ps_const_mem;
static char *vs_tgsi, *ps_tgsi;
static bool vg_ready;
static uint32_t vg_draws;
static uint32_t next_obj = 16;

typedef struct { uint32_t id, bytes, alloc; uint8_t *back; bool created, attached, ctx; } vres_t;
static void vres_abort(vres_t *r) {
    if (r->id) {
        if (r->ctx) virtgpu_ctx_detach_resource(r->id);
        if (r->created) virtgpu_resource_unref(r->id);
        r->id = 0;
    }
    if (r->back) { kfree_aligned(r->back); r->back = NULL; }
}
static bool vres_alloc(vres_t *r, uint32_t target, uint32_t format, uint32_t bind,
                       uint32_t w, uint32_t h, uint32_t depth, uint32_t bytes, uint32_t flags) {
    memset(r, 0, sizeof *r);
    r->bytes = bytes; r->alloc = (bytes + 4095u) & ~4095u; if (!r->alloc) r->alloc = 4096;
    r->back = kmalloc_aligned(r->alloc, 4096);
    if (!r->back) return false;
    memset(r->back, 0, bytes);
    r->id = virtgpu_alloc_resource_id();
    if (!virtgpu_resource_create_3d(r->id, target, format, bind, w, h, depth, flags)) { vres_abort(r); return false; }
    r->created = true;
    if (!virtgpu_resource_attach_backing(r->id, dma_addr(r->back), bytes)) { vres_abort(r); return false; }
    r->attached = true;
    if (!virtgpu_ctx_attach_resource(r->id)) { vres_abort(r); return false; }
    r->ctx = true;
    return true;
}
static void vres_release(vres_t *r) {
    if (r->id) {
        if (r->ctx) virtgpu_ctx_detach_resource(r->id);
        if (r->created) virtgpu_resource_unref(r->id);
        r->id = 0;
    }
    if (r->back) { kfree_aligned(r->back); r->back = NULL; }
}

/* ---------------- SM3 -> TGSI text translation ---------------- */
typedef struct {
    bool ok;
    int ntemps;                        /* highest TEMP index declared */
    int max_const;                     /* highest CONST row read, -1 if none */
    int max_input;                     /* highest vertex input slot used */
    int max_sampler;
    int pos_temp;                      /* vertex position scratch TEMP */
    int corr_row;                      /* vertex viewport/depth correction CONST row */
    bool uses_c255;                    /* shader_gpu half-pixel constant present */
    bool uses_flow;                    /* IFC/ELSE/ENDIF structured flow present */
    int branch_temp;                   /* scratch TEMP for IFC condition results */
    int flow_depth; bool flow_else[24];
    int input_semantic[16];            /* fragment: SM3 input slot -> generic semantic */
    int ps_sem_reg[16];                /* fragment: generic semantic -> TGSI IN index */
    int output_semantic[16];           /* vertex: SM3 output reg -> generic semantic */
    bool input_decl[16], input_used[16], sem_used[16], output_used[16], sampler_used[8];
} tinfo_t;

static int sm3_rtype(uint32_t t) { return (int)(((t >> 28) & 7u) | ((t >> 8) & 24u)); }
static int sm3_op(uint32_t t) { return (int)(t & 0xFFFFu); }
static int sm3_nops(uint32_t t) { return (int)((t >> 24) & 15u); }

static bool sm3_mask_ok(int mask) {
    if (!mask) return true;
    int lo = 4, hi = -1;
    for (int i = 0; i < 4; i++) if (mask & (1 << i)) { if (i < lo) lo = i; if (i > hi) hi = i; }
    for (int i = 0; i < 4; i++) if (i >= lo && i <= hi && !(mask & (1 << i))) return false;
    return true;
}
static bool fmt_src(uint32_t s, bool vertex, const tinfo_t *ti, char *out, int cap) {
    int rt = sm3_rtype(s), idx = (int)(s & 0x7FFu), reg = idx;
    const char *file = NULL;
    if (rt == SMR_TEMP) { file = "TEMP"; if (idx > VIRGL_MAX_SM3_REGS) return false; }
    else if (rt == SMR_INPUT) {
        if (vertex) { file = "IN"; if (idx >= 16) return false; }
        else {
            if (idx >= 16 || ti->input_semantic[idx] < 0) return false;
            int sem = ti->input_semantic[idx]; reg = ti->ps_sem_reg[sem];
            if (reg < 0) return false;
            file = "IN";
        }
    } else if (rt == SMR_CONST) { if (idx >= VIRGL_MAX_CONST) return false; file = "CONST"; }
    else if (rt == SMR_OUTPUT) {
        if (!vertex) return false;
        if (idx == 0) { file = "TEMP"; reg = ti->pos_temp; } else file = "OUT";
    } else if (rt == SMR_COLOR) { if (vertex) return false; file = "OUT"; reg = 0; }
    else return false;
    static const char swz[5] = "xyzw";
    int c0 = (int)((s >> 16) & 3), c1 = (int)((s >> 18) & 3), c2 = (int)((s >> 20) & 3), c3 = (int)((s >> 22) & 3);
    char ref[48];
    snprintf(ref, sizeof ref, "%s[%d].%c%c%c%c", file, reg, swz[c0], swz[c1], swz[c2], swz[c3]);
    int mod = (int)((s >> 24) & 0xFu);
    if (mod == 0) snprintf(out, (size_t)cap, "%s", ref);
    else if (mod == 1) snprintf(out, (size_t)cap, "-%s", ref);
    else if (mod == 11) snprintf(out, (size_t)cap, "|%s|", ref);
    else if (mod == 12) snprintf(out, (size_t)cap, "-|%s|", ref);
    else return false;
    return true;
}
static bool fmt_dst(uint32_t d, bool vertex, const tinfo_t *ti, char *out, int cap, int *mask_out, bool *sat_out) {
    int rt = sm3_rtype(d), idx = (int)(d & 0x7FFu), reg = idx;
    const char *file = NULL;
    if (rt == SMR_TEMP) { file = "TEMP"; if (idx > VIRGL_MAX_SM3_REGS) return false; }
    else if (rt == SMR_OUTPUT) {
        if (!vertex) return false;
        if (idx == 0) { file = "TEMP"; reg = ti->pos_temp; } else file = "OUT";
    } else if (rt == SMR_COLOR) { if (vertex) return false; file = "OUT"; reg = 0; }
    else return false;
    int mask = (int)((d >> 16) & 15u);
    if (!sm3_mask_ok(mask)) return false;
    *mask_out = mask; *sat_out = ((d >> 20) & 1u) != 0;
    if (!mask) { out[0] = 0; return true; }
    char m[6]; int k = 0;
    if (mask != 15) { m[k++] = '.'; for (int i = 0; i < 4; i++) if (mask & (1 << i)) m[k++] = "xyzw"[i]; }
    m[k] = 0;
    snprintf(out, (size_t)cap, "%s[%d]%s", file, reg, m);
    return true;
}

/* Const rows are supplied by the caller (already populated from gpu3d_draw.ps/vs
 * constants); SM3 DEF rows are overlaid here. Vertex correction constants are
 * stored in row255 (shader_gpu) or a fresh row appended after the used rows. */
static bool sm3_to_tgsi(const uint32_t *w, uint32_t nw, bool vertex, int vw, int vh,
                        float (*cbuf)[4], str_t *out, tinfo_t *ti) {
    memset(ti, 0, sizeof *ti);
    ti->max_const = -1; ti->max_sampler = -1; ti->max_input = -1; ti->ntemps = -1;
    for (int i = 0; i < 16; i++) { ti->input_semantic[i] = -1; ti->ps_sem_reg[i] = -1; ti->output_semantic[i] = -1; }
    if (!w || nw < 3) return false;
    uint32_t want = vertex ? 0xFFFE0300u : 0xFFFF0300u;
    if (w[0] != want || w[nw - 1] != 0xFFFFu) return false;
    /* Pass 1a: declarations and DEF immediates. */
    for (uint32_t pc = 1; pc < nw - 1;) {
        uint32_t t = w[pc]; int op = sm3_op(t), n = sm3_nops(t);
        if (op == 0xFFFF) break;
        if (pc + 1u + (uint32_t)n > nw - 1u) return false;
        if (op == SMO_DCL) {
            if (n != 2) return false;
            uint32_t usage = w[pc + 1], d = w[pc + 2];
            int rt = sm3_rtype(d), idx = (int)(d & 0x7FFu);
            if (vertex) {
                if (rt == SMR_INPUT) {
                    if (idx >= 16) return false;
                    ti->input_decl[idx] = true; if (idx > ti->max_input) ti->max_input = idx;
                } else if (rt == SMR_OUTPUT) {
                    if (idx >= 16) return false;
                    ti->output_used[idx] = true;
                    if (idx != 0) {
                        int sem = (int)((usage >> 16) & 31u);
                        if (sem >= 16) return false;
                        ti->output_semantic[idx] = sem;
                    }
                } else return false;
            } else {
                if (rt == SMR_INPUT) {
                    if (idx >= 16) return false;
                    int sem = (int)((usage >> 16) & 31u);
                    if (sem >= 16) return false;
                    ti->input_semantic[idx] = sem; ti->sem_used[sem] = true;
                    ti->input_decl[idx] = true; if (idx > ti->max_input) ti->max_input = idx;
                } else if (rt == SMR_SAMPLER) {
                    if (idx >= 8) return false;
                    ti->sampler_used[idx] = true; if (idx > ti->max_sampler) ti->max_sampler = idx;
                } else return false;
            }
        } else if (op == SMO_DEF) {
            if (n != 5) return false;
            uint32_t d = w[pc + 1]; int rt = sm3_rtype(d), idx = (int)(d & 0x7FFu);
            if (rt != SMR_CONST || idx >= VIRGL_MAX_CONST) return false;
            memcpy(cbuf[idx], w + pc + 2, 16);
        } else if (op == SMO_IFC || op == SMO_ELSE || op == SMO_ENDIF) {
            if (op == SMO_IFC && n != 2) return false;
            if ((op == SMO_ELSE || op == SMO_ENDIF) && n != 0) return false;
        }
        pc += 1u + (uint32_t)n;
    }
    /* Pass 1b: register usage scan of executable instructions. */
    uint32_t max_temp = 0;
    for (uint32_t pc = 1; pc < nw - 1;) {
        uint32_t t = w[pc]; int op = sm3_op(t), n = sm3_nops(t);
        if (op == 0xFFFF) break;
        if (op == SMO_IFC || op == SMO_ELSE || op == SMO_ENDIF) {
            if (pc + 1u + (uint32_t)n > nw - 1u) return false;
            if (op == SMO_IFC) {
                if (n != 2 || ti->flow_depth >= 24) return false;
                ti->uses_flow = true;
                ti->flow_else[ti->flow_depth++] = false;
                for (int i = 0; i < 2; i++) {
                    uint32_t a = w[pc + 1 + (uint32_t)i];
                    int rt = sm3_rtype(a), idx = (int)(a & 0x7FFu);
                    if (rt == SMR_TEMP) { if (idx >= VIRGL_MAX_TEMPS) return false; if ((uint32_t)idx > max_temp) max_temp = (uint32_t)idx; }
                    else if (rt == SMR_CONST) {
                        if (idx >= VIRGL_MAX_CONST) return false;
                        if (idx > ti->max_const) ti->max_const = idx;
                        if (idx == 255) ti->uses_c255 = true;
                    } else if (rt == SMR_INPUT) {
                        if (vertex) { if (idx >= 16) return false; if (idx > ti->max_input) ti->max_input = idx; ti->input_decl[idx] = true; }
                        else if (idx >= 16 || ti->input_semantic[idx] < 0) return false;
                    } else return false;
                }
            } else if (op == SMO_ELSE) {
                if (n != 0 || !ti->flow_depth || ti->flow_else[ti->flow_depth - 1]) return false;
                ti->flow_else[ti->flow_depth - 1] = true;
            } else {
                if (n != 0 || !ti->flow_depth) return false;
                ti->flow_depth--;
            }
            pc += 1u + (uint32_t)n;
            continue;
        }
        if (op != SMO_DCL && op != SMO_DEF) {
            int need = -1;
            switch (op) {
            case SMO_MOV: case SMO_RCP: case SMO_RSQ: case SMO_EXP: case SMO_LOG: case SMO_FRC: need = 2; break;
            case SMO_ADD: case SMO_SUB: case SMO_MUL: case SMO_DP3: case SMO_DP4: case SMO_MIN: case SMO_MAX:
            case SMO_SLT: case SMO_SGE: need = 3; break;
            case SMO_MAD: need = 4; break;
            case SMO_TEX: case SMO_TEXL: need = 3; break;
            default: return false;
            }
            if (n != need) return false;
            for (int i = 0; i < n; i++) {
                uint32_t a = w[pc + 1 + (uint32_t)i];
                int rt = sm3_rtype(a), idx = (int)(a & 0x7FFu);
                if (rt == SMR_TEMP) { if (idx >= VIRGL_MAX_TEMPS) return false; if ((uint32_t)idx > max_temp) max_temp = (uint32_t)idx; }
                else if (rt == SMR_CONST) {
                    if (idx >= VIRGL_MAX_CONST) return false;
                    if (idx > ti->max_const) ti->max_const = idx;
                    if (idx == 255) ti->uses_c255 = true;
                } else if (rt == SMR_INPUT) {
                    if (vertex) { if (idx >= 16) return false; if (idx > ti->max_input) ti->max_input = idx; ti->input_decl[idx] = true; }
                    else if (idx >= 16 || ti->input_semantic[idx] < 0) return false;
                } else if (rt == SMR_OUTPUT) {
                    if (!vertex || idx >= 16) return false;
                    ti->output_used[idx] = true;
                    if (idx != 0 && ti->output_semantic[idx] < 0) return false;
                } else if (rt == SMR_COLOR) {
                    if (vertex) return false;
                } else if (rt == SMR_SAMPLER) {
                    if (vertex || i != 2) return false;
                    if (idx >= 8 || !ti->sampler_used[idx]) return false;
                }
            }
        }
        pc += 1u + (uint32_t)n;
    }
    if (ti->flow_depth) return false;
    bool any_temp = max_temp > 0;
    for (uint32_t pc = 1; pc < nw - 1;) {
        uint32_t t = w[pc]; int op = sm3_op(t), n = sm3_nops(t);
        if (op == 0xFFFF) break;
        if (op == SMO_DCL || op == SMO_DEF) { pc += 1u + (uint32_t)n; continue; }
        /* any TEMP register present at all, including TEMP[0] */
        for (int i = 0; i < n; i++) {
            uint32_t a = w[pc + 1 + (uint32_t)i];
            if (sm3_rtype(a) == SMR_TEMP) any_temp = true;
        }
        pc += 1u + (uint32_t)n;
    }
    int ntemps = any_temp ? (int)max_temp : -1;
    if (vertex) {
        float invw = vw > 0 ? 1.0f / (float)vw : 0.0f, invh = vh > 0 ? 1.0f / (float)vh : 0.0f;
        if (ti->uses_c255) {
            ti->corr_row = 255;
            cbuf[255][0] = -invw; cbuf[255][1] = invh; cbuf[255][2] = 0.0f; cbuf[255][3] = 2.0f;
            if (ti->max_const < 255) ti->max_const = 255;
        } else {
            int row = ti->max_const + 1;
            if (row >= 255) return false;
            ti->corr_row = row;
            cbuf[row][0] = invw; cbuf[row][1] = -invh; cbuf[row][2] = 0.0f; cbuf[row][3] = 2.0f;
            if (row > ti->max_const) ti->max_const = row;
        }
        ti->pos_temp = ntemps + 1;
        if (ti->pos_temp >= VIRGL_MAX_TEMPS) return false;
        ntemps = ti->pos_temp;
    }
    ti->branch_temp = -1;
    if (ti->uses_flow) {
        int bt = ntemps + 1;
        if (bt >= VIRGL_MAX_TEMPS) return false;
        ti->branch_temp = bt; ntemps = bt;
    }
    ti->ntemps = ntemps;
    /* Assign compact TGSI input registers for fragment semantics. */
    if (!vertex) {
        int k = 0;
        for (int sem = 0; sem < 16; sem++) if (ti->sem_used[sem]) ti->ps_sem_reg[sem] = k++;
    }
    /* Emit TGSI text. */
    out->n = 0; out->bad = false; out->s[0] = 0;
    str_put(out, vertex ? "VERT\n" : "FRAG\n");
    if (vertex) {
        for (int i = 0; i <= ti->max_input && i < 16; i++) if (ti->input_decl[i]) str_fmt(out, "DCL IN[%d]\n", i);
        str_put(out, "DCL OUT[0], POSITION\n");
        for (int r = 1; r < 16; r++) if (ti->output_used[r]) {
            if (ti->output_semantic[r] < 0) return false;
            str_fmt(out, "DCL OUT[%d], GENERIC[%d]\n", r, ti->output_semantic[r]);
        }
    } else {
        for (int sem = 0; sem < 16; sem++) if (ti->sem_used[sem])
            str_fmt(out, "DCL IN[%d], GENERIC[%d], PERSPECTIVE\n", ti->ps_sem_reg[sem], sem);
        str_put(out, "DCL OUT[0], COLOR\n");
        for (int i = 0; i <= ti->max_sampler && i < 8; i++) if (ti->sampler_used[i]) str_fmt(out, "DCL SAMP[%d]\n", i);
    }
    if (ti->max_const >= 0) {
        if (ti->max_const == 0) str_put(out, "DCL CONST[0]\n");
        else str_fmt(out, "DCL CONST[0..%d]\n", ti->max_const);
    }
    if (ntemps >= 0) {
        if (ntemps == 0) str_put(out, "DCL TEMP[0]\n");
        else str_fmt(out, "DCL TEMP[0..%d]\n", ntemps);
    }
    /* Pass 2: instructions. */
    for (uint32_t pc = 1; pc < nw - 1;) {
        uint32_t t = w[pc]; int op = sm3_op(t), n = sm3_nops(t);
        if (op == 0xFFFF) break;
        if (op == SMO_DCL || op == SMO_DEF) { pc += 1u + (uint32_t)n; continue; }
        if (op == SMO_IFC) {
            int cmp = (int)((t >> 16) & 255u);
            const char *cname = cmp == 1 ? "SGT" : cmp == 2 ? "SEQ" : cmp == 3 ? "SGE" :
                                cmp == 4 ? "SLT" : cmp == 5 ? "SNE" : cmp == 6 ? "SLE" : NULL;
            if (!cname || ti->branch_temp < 0) return false;
            char a[64], b[64];
            if (!fmt_src(w[pc + 1], vertex, ti, a, sizeof a) || !fmt_src(w[pc + 2], vertex, ti, b, sizeof b)) return false;
            str_fmt(out, "  %s TEMP[%d].x, %s, %s\n", cname, ti->branch_temp, a, b);
            str_fmt(out, "  IF TEMP[%d].xxxx\n", ti->branch_temp);
            pc += 1u + (uint32_t)n; continue;
        }
        if (op == SMO_ELSE) { str_put(out, "  ELSE\n"); pc += 1u + (uint32_t)n; continue; }
        if (op == SMO_ENDIF) { str_put(out, "  ENDIF\n"); pc += 1u + (uint32_t)n; continue; }
        char dst[64]; int mask = 0; bool sat = false;
        if (!fmt_dst(w[pc + 1], vertex, ti, dst, sizeof dst, &mask, &sat)) return false;
        if (!mask) { pc += 1u + (uint32_t)n; continue; }
        const char *mn = NULL; int nsrc = 0;
        switch (op) {
        case SMO_MOV: mn = "MOV"; nsrc = 1; break;
        case SMO_ADD: mn = "ADD"; nsrc = 2; break;
        case SMO_SUB: mn = "SUB"; nsrc = 2; break;
        case SMO_MAD: mn = "MAD"; nsrc = 3; break;
        case SMO_MUL: mn = "MUL"; nsrc = 2; break;
        case SMO_RCP: mn = "RCP"; nsrc = 1; break;
        case SMO_RSQ: mn = "RSQ"; nsrc = 1; break;
        case SMO_DP3: mn = "DP3"; nsrc = 2; break;
        case SMO_DP4: mn = "DP4"; nsrc = 2; break;
        case SMO_MIN: mn = "MIN"; nsrc = 2; break;
        case SMO_MAX: mn = "MAX"; nsrc = 2; break;
        case SMO_SLT: mn = "SLT"; nsrc = 2; break;
        case SMO_SGE: mn = "SGE"; nsrc = 2; break;
        case SMO_EXP: mn = "EX2"; nsrc = 1; break;
        case SMO_LOG: mn = "LG2"; nsrc = 1; break;
        case SMO_FRC: mn = "FRC"; nsrc = 1; break;
        case SMO_TEX: mn = "TEX"; nsrc = 2; break;
        case SMO_TEXL: mn = "TXL"; nsrc = 2; break;
        default: return false;
        }
        if (sat && !(op == SMO_MOV || op == SMO_ADD || op == SMO_SUB || op == SMO_MUL || op == SMO_MAD ||
                     op == SMO_MIN || op == SMO_MAX || op == SMO_DP3 || op == SMO_DP4)) return false;
        str_fmt(out, "  %s%s %s", mn, sat ? "_SAT" : "", dst);
        if (op == SMO_TEX || op == SMO_TEXL) {
            char coord[64];
            if (!fmt_src(w[pc + 2], vertex, ti, coord, sizeof coord)) return false;
            uint32_t st = w[pc + 3]; int slot = (int)(st & 0x7FFu);
            if (sm3_rtype(st) != SMR_SAMPLER || vertex || slot < 0 || slot >= 8 || !ti->sampler_used[slot]) return false;
            /* TGSI TEX/TXL both take (dst, coord, sampler, target); TXL reads
             * the explicit LOD from coord.w, which shader_gpu places there. */
            str_fmt(out, ", %s, SAMP[%d], 2D\n", coord, slot);
        } else {
            for (int i = 0; i < nsrc; i++) {
                char s[64];
                if (!fmt_src(w[pc + 2 + (uint32_t)i], vertex, ti, s, sizeof s)) return false;
                str_fmt(out, ", %s", s);
            }
            str_put(out, "\n");
        }
        pc += 1u + (uint32_t)n;
    }
    if (vertex) {
        int p = ti->pos_temp, c = ti->corr_row;
        if (ti->uses_c255)
            str_fmt(out, "  MAD OUT[0].x, TEMP[%d].wwww, -CONST[%d].xxxx, TEMP[%d].xxxx\n", p, c, p);
        else
            str_fmt(out, "  MAD OUT[0].x, TEMP[%d].wwww, CONST[%d].xxxx, TEMP[%d].xxxx\n", p, c, p);
        if (ti->uses_c255)
            str_fmt(out, "  MAD OUT[0].y, TEMP[%d].wwww, -CONST[%d].yyyy, TEMP[%d].yyyy\n", p, c, p);
        else
            str_fmt(out, "  MAD OUT[0].y, TEMP[%d].wwww, CONST[%d].yyyy, TEMP[%d].yyyy\n", p, c, p);
        str_fmt(out, "  MAD OUT[0].z, TEMP[%d].zzzz, CONST[%d].wwww, -TEMP[%d].wwww\n", p, c, p);
        str_fmt(out, "  MOV OUT[0].w, TEMP[%d].wwww\n", p);
    }
    str_put(out, "END\n");
    if (out->bad) return false;
    ti->ok = true;
    return true;
}

/* ---------------- virgl command encoders ---------------- */
typedef struct { int type; uint32_t handle; } vobj_t;
typedef struct { vobj_t o[40]; int n; } vobjs_t;
static uint32_t obj_new(vobjs_t *l, int type) {
    uint32_t h = next_obj++;
    if (l->n < 40) { l->o[l->n].type = type; l->o[l->n].handle = h; l->n++; }
    return h;
}
static void emit_shader(vcmd_t *b, uint32_t handle, int type, const char *text) {
    int len = (int)strlen(text) + 1;
    int dw = (len + 3) / 4;
    cmd_hdr(b, VIRGL_CCMD_CREATE_OBJECT, VIRGL_OBJ_SHADER, 5 + dw);
    cmd_dw(b, handle); cmd_dw(b, (uint32_t)type); cmd_dw(b, (uint32_t)len); cmd_dw(b, 4096u); cmd_dw(b, 0);
    for (int i = 0; i < dw; i++) {
        uint8_t tmp[4] = { 0, 0, 0, 0 };
        for (int k = 0; k < 4 && i * 4 + k < len; k++) tmp[k] = (uint8_t)text[i * 4 + k];
        uint32_t v; memcpy(&v, tmp, 4); cmd_dw(b, v);
    }
}
static void emit_bind_shader(vcmd_t *b, uint32_t handle, int type) {
    cmd_hdr(b, VIRGL_CCMD_BIND_SHADER, 0, 2); cmd_dw(b, handle); cmd_dw(b, (uint32_t)type);
}
static void emit_surface(vcmd_t *b, uint32_t handle, uint32_t res, uint32_t format) {
    cmd_hdr(b, VIRGL_CCMD_CREATE_OBJECT, VIRGL_OBJ_SURFACE, 5);
    cmd_dw(b, handle); cmd_dw(b, res); cmd_dw(b, format); cmd_dw(b, 0); cmd_dw(b, 0);
}
static void emit_sampler_view(vcmd_t *b, uint32_t handle, uint32_t res, uint32_t format) {
    cmd_hdr(b, VIRGL_CCMD_CREATE_OBJECT, VIRGL_OBJ_SAMPLER_VIEW, 6);
    cmd_dw(b, handle); cmd_dw(b, res); cmd_dw(b, format | (VIRGL_PIPE_TEXTURE_2D << 24));
    cmd_dw(b, 0); cmd_dw(b, 0); cmd_dw(b, 0x688u);           /* identity swizzle X,Y,Z,W */
}
/* D3D/SVGA3D address modes (1 wrap, 2 mirror, 3 clamp, 4 border) to
 * Gallium/virgl PIPE_TEX_WRAP values. Unknown modes are rejected by draw
 * validation before encoding. */
static int map_pipe_wrap(uint32_t d3d_address) {
    switch (d3d_address) {
    case 1u: return 0;   /* PIPE_TEX_WRAP_REPEAT */
    case 2u: return 4;   /* PIPE_TEX_WRAP_MIRROR_REPEAT */
    case 3u: return 2;   /* PIPE_TEX_WRAP_CLAMP_TO_EDGE */
    case 4u: return 3;   /* PIPE_TEX_WRAP_CLAMP_TO_BORDER */
    default: return -1;
    }
}
static void emit_sampler_state(vcmd_t *b, uint32_t handle, const gpu3d_texture_t *t) {
    int ws = map_pipe_wrap(t->address_u), wt = map_pipe_wrap(t->address_v);
    if (ws < 0) ws = 2;
    if (wt < 0) wt = 2;
    int minf = t->linear ? 1 : 0, magf = t->linear ? 1 : 0;
    /* S0: wrap_s/t/r, min image filter, mip filter, mag image filter.
     * PIPE_TEX_MIPFILTER_NONE is 2 in Gallium (these textures have one level). */
    uint32_t s0 = (uint32_t)ws | ((uint32_t)wt << 3) | ((uint32_t)ws << 6) |
                  ((uint32_t)minf << 9) | (2u << 11) | ((uint32_t)magf << 13);
    uint32_t p = t->border;
    float r = (float)((p >> 16) & 255u) / 255.0f;
    float g = (float)((p >> 8) & 255u) / 255.0f;
    float bl = (float)(p & 255u) / 255.0f;
    float a = (float)((p >> 24) & 255u) / 255.0f;
    cmd_hdr(b, VIRGL_CCMD_CREATE_OBJECT, VIRGL_OBJ_SAMPLER_STATE, 9);
    cmd_dw(b, handle); cmd_dw(b, s0); cmd_f(b, 0.0f); cmd_f(b, 0.0f); cmd_f(b, 1000.0f);
    cmd_f(b, r); cmd_f(b, g); cmd_f(b, bl); cmd_f(b, a);
}
static void emit_vertex_elements(vcmd_t *b, uint32_t handle, int slots) {
    cmd_hdr(b, VIRGL_CCMD_CREATE_OBJECT, VIRGL_OBJ_VERTEX_ELEMENTS, 1 + slots * 4);
    cmd_dw(b, handle);
    for (int i = 0; i < slots; i++) {
        cmd_dw(b, (uint32_t)i * 16u); cmd_dw(b, 0); cmd_dw(b, 0); cmd_dw(b, VIRGL_FORMAT_R32G32B32A32_FLOAT);
    }
}
static int map_pipe_cmp(uint32_t f) { return (f >= 1 && f <= 8) ? (int)f - 1 : VIRGL_PIPE_FUNC_NEVER; }
static int map_pipe_factor(uint32_t d3d) {
    switch (d3d) {
    case 1: return 0x11; case 2: return 1; case 3: return 2; case 4: return 0x12;
    case 5: return 3; case 6: return 0x13; case 7: return 4; case 8: return 0x14;
    case 9: return 5; case 10: return 0x15; case 11: return 6; case 12: return 7; case 13: return 0x17;
    default: return 0;
    }
}
static int map_pipe_blendop(uint32_t d3d) { return (d3d >= 1 && d3d <= 5) ? (int)d3d - 1 : 0; }
static void emit_rasterizer(vcmd_t *b, uint32_t handle, const gpu3d_draw_t *d) {
    int cull = d->cull >= 1 && d->cull <= 3 ? (int)d->cull - 1 : 0;
    /* D3D's viewport has y pointing down, GL's y points up (the colour readback
     * flips rows back). A triangle that is clockwise in D3D's screen space is
     * counter-clockwise in GL window space, so the GL front-face rule is the
     * opposite of D3D's FrontCounterClockwise flag. */
    uint32_t s0 = (1u << 1) | (1u << 29) | ((uint32_t)cull << 8) | (d->front_ccw ? 0 : (1u << 15));
    cmd_hdr(b, VIRGL_CCMD_CREATE_OBJECT, VIRGL_OBJ_RASTERIZER, 9);
    cmd_dw(b, handle); cmd_dw(b, s0); cmd_f(b, 1.0f); cmd_dw(b, 0); cmd_dw(b, 0);
    cmd_f(b, 1.0f); cmd_f(b, 0.0f); cmd_f(b, 0.0f); cmd_f(b, 0.0f);
}
static void emit_blend(vcmd_t *b, uint32_t handle, const gpu3d_draw_t *d) {
    uint32_t s2 = (d->blend ? 1u : 0u) |
        ((uint32_t)map_pipe_blendop(d->blend_op) << 1) |
        ((uint32_t)map_pipe_factor(d->src_blend) << 4) | ((uint32_t)map_pipe_factor(d->dst_blend) << 9) |
        ((uint32_t)map_pipe_blendop(d->alpha_op) << 14) |
        ((uint32_t)map_pipe_factor(d->src_alpha) << 17) | ((uint32_t)map_pipe_factor(d->dst_alpha) << 22) |
        ((uint32_t)(d->color_mask & 15u) << 27);
    cmd_hdr(b, VIRGL_CCMD_CREATE_OBJECT, VIRGL_OBJ_BLEND, 11);
    cmd_dw(b, handle); cmd_dw(b, 0); cmd_dw(b, 0); cmd_dw(b, s2);
    for (int i = 1; i < 8; i++) cmd_dw(b, 0);
}
static void emit_dsa(vcmd_t *b, uint32_t handle, const gpu3d_draw_t *d) {
    bool de = d->depth && d->depth_test;
    bool dw = d->depth && d->depth_write;
    uint32_t s0 = (de ? 1u : 0u) | (dw ? 2u : 0u) | ((uint32_t)map_pipe_cmp(d->depth_func) << 2);
    cmd_hdr(b, VIRGL_CCMD_CREATE_OBJECT, VIRGL_OBJ_DSA, 5);
    cmd_dw(b, handle); cmd_dw(b, s0); cmd_dw(b, 0); cmd_dw(b, 0); cmd_f(b, 0.0f);
}
static void emit_constants(vcmd_t *b, int type, const float (*rows)[4], int nrows) {
    cmd_hdr(b, VIRGL_CCMD_SET_CONSTANT_BUFFER, 0, 2 + nrows * 4);
    cmd_dw(b, (uint32_t)type); cmd_dw(b, 0);
    cmd_bytes(b, rows, (uint32_t)nrows * 16u);
}

static bool virgl_init(void) {
    if (vg_ready) return true;
    if (!virtgpu_virgl_available()) return false;
    cmdbuf = kmalloc_aligned(VCMD_BYTES, 4096);
    vs_const_mem = kmalloc(256 * 16); ps_const_mem = kmalloc(256 * 16);
    vs_tgsi = kmalloc(16384); ps_tgsi = kmalloc(16384);
    if (!cmdbuf || !vs_const_mem || !ps_const_mem || !vs_tgsi || !ps_tgsi) {
        if (cmdbuf) kfree_aligned(cmdbuf); cmdbuf = NULL;
        kfree(vs_const_mem); vs_const_mem = NULL; kfree(ps_const_mem); ps_const_mem = NULL;
        kfree(vs_tgsi); vs_tgsi = NULL; kfree(ps_tgsi); ps_tgsi = NULL;
        return false;
    }
    if (!virtgpu_virgl_ctx_create()) {
        klog("gpu: virgl context creation failed; CPU fallback retained");
        kfree_aligned(cmdbuf); cmdbuf = NULL;
        kfree(vs_const_mem); vs_const_mem = NULL; kfree(ps_const_mem); ps_const_mem = NULL;
        kfree(vs_tgsi); vs_tgsi = NULL; kfree(ps_tgsi); ps_tgsi = NULL;
        return false;
    }
    vg_ready = true;
    klog("gpu: VirtIO GPU virgl 3D context ready (host virglrenderer)");
    return true;
}
static bool virgl_available(void) { return vg_ready && virtgpu_virgl_available(); }
static bool virgl_float_depth(void) { return virgl_available(); }
static uint32_t virgl_completed_draws(void) { return vg_draws; }

static bool virgl_draw(const gpu3d_draw_t *d) {
    if (!virgl_available() || !d || !d->color || !d->vertices || !d->indices) return false;
    if (!d->width || !d->height || d->width > 2048 || d->height > 2048 || d->color_pitch < d->width * 4) return false;
    if (d->depth && d->depth_pitch < d->width * 4) return false;
    if (!d->input_slots || d->input_slots > 16 || !d->input_mask || (d->input_mask >> d->input_slots)) return false;
    if (!d->nvertices || d->nvertices > 65536 || d->nindices < 3 || d->nindices > 196608) return false;
    if (!d->vs.words || !d->ps.words || !d->vs.nwords || !d->ps.nwords || !d->vs.serial || !d->ps.serial) return false;
    if (d->vs.nconstants > 256 || d->ps.nconstants > 224 || (d->vs.nconstants && !d->vs.constants) ||
        (d->ps.nconstants && !d->ps.constants)) return false;
    if (!d->vw || !d->vh || d->vx > d->width || d->vy > d->height ||
        d->vw > d->width - d->vx || d->vh > d->height - d->vy) return false;
    if (!(d->minz >= 0 && d->maxz <= 1 && d->minz <= d->maxz)) return false;
    if (d->ntextures > GPU3D_MAX_TEXTURES) return false;
    for (uint32_t i = 0; i < d->nindices; i++) if (d->indices[i] >= d->nvertices) return false;
    for (uint32_t i = 0; i < d->ntextures; i++) {
        const gpu3d_texture_t *t = &d->texture[i];
        if (!t->data || !t->width || !t->height || t->width > 2048 || t->height > 2048 || t->pitch < t->width * 4) return false;
        if (t->address_u < 1u || t->address_u > 4u || t->address_v < 1u || t->address_v > 4u) return false;
    }
    int W = (int)d->width, H = (int)d->height;
    bool need_depth = d->depth != NULL;
    float (*vcb)[4] = (float (*)[4])vs_const_mem, (*pcb)[4] = (float (*)[4])ps_const_mem;
    memset(vcb, 0, 256 * 16); memset(pcb, 0, 256 * 16);
    if (d->vs.nconstants) memcpy(vcb, d->vs.constants, (size_t)d->vs.nconstants * 16);
    if (d->ps.nconstants) memcpy(pcb, d->ps.constants, (size_t)d->ps.nconstants * 16);
    str_t vstr = { vs_tgsi, 0, 16384, false }, pstr = { ps_tgsi, 0, 16384, false };
    tinfo_t vinfo, pinfo;
    if (!sm3_to_tgsi(d->vs.words, d->vs.nwords, true, (int)d->vw, (int)d->vh, vcb, &vstr, &vinfo)) return false;
    if (!sm3_to_tgsi(d->ps.words, d->ps.nwords, false, (int)d->vw, (int)d->vh, pcb, &pstr, &pinfo)) return false;
    if (pinfo.max_sampler >= (int)d->ntextures) return false;
    uint32_t color_format = d->bgra ? VIRGL_FORMAT_B8G8R8A8_UNORM : VIRGL_FORMAT_R8G8B8A8_UNORM;
    vres_t color = { 0 }, depth = { 0 }, vbo = { 0 }, ibo = { 0 }, tex[GPU3D_MAX_TEXTURES];
    for (int i = 0; i < GPU3D_MAX_TEXTURES; i++) memset(&tex[i], 0, sizeof tex[i]);
    vcmd_t b = { (uint32_t *)cmdbuf, 0, VCMD_BYTES / 4, false };
    vobjs_t objs; objs.n = 0;
    bool done = false, submitted = false;
    /* Render target: the CPU canvas is top-row first; GL FBO row 0 is the
     * bottom, so upload/download transpose rows explicitly (no Y_0_TOP flag). */
    if (!vres_alloc(&color, VIRGL_PIPE_TEXTURE_2D, color_format, VIRGL_BIND_RENDER_TARGET,
                    (uint32_t)W, (uint32_t)H, 1, (uint32_t)W * (uint32_t)H * 4u, 0)) goto fail;
    for (int y = 0; y < H; y++)
        memcpy(color.back + (size_t)(H - 1 - y) * (size_t)W * 4, d->color + (size_t)y * d->color_pitch, (size_t)W * 4);
    if (!virtgpu_transfer_3d(color.id, false, (uint32_t)W, (uint32_t)H, 1, (uint32_t)W * 4)) goto fail;
    if (need_depth) {
        if (!vres_alloc(&depth, VIRGL_PIPE_TEXTURE_2D, VIRGL_FORMAT_Z32_FLOAT, VIRGL_BIND_DEPTH_STENCIL,
                        (uint32_t)W, (uint32_t)H, 1, (uint32_t)W * (uint32_t)H * 4u, 0)) goto fail;
        for (int y = 0; y < H; y++)
            memcpy(depth.back + (size_t)(H - 1 - y) * (size_t)W * 4,
                   (const uint8_t *)d->depth + (size_t)y * d->depth_pitch, (size_t)W * 4);
        if (!virtgpu_transfer_3d(depth.id, false, (uint32_t)W, (uint32_t)H, 1, (uint32_t)W * 4)) goto fail;
    }
    uint32_t vbytes = d->nvertices * d->input_slots * 16u, ibytes = d->nindices * 2u;
    if (!vres_alloc(&vbo, VIRGL_PIPE_BUFFER, 0, VIRGL_BIND_VERTEX_BUFFER, vbytes, 1, 1, vbytes, 0)) goto fail;
    memcpy(vbo.back, d->vertices, vbytes);
    if (!virtgpu_transfer_3d(vbo.id, false, vbytes, 1, 1, 0)) goto fail;
    if (!vres_alloc(&ibo, VIRGL_PIPE_BUFFER, 0, VIRGL_BIND_INDEX_BUFFER, ibytes, 1, 1, ibytes, 0)) goto fail;
    memcpy(ibo.back, d->indices, ibytes);
    if (!virtgpu_transfer_3d(ibo.id, false, ibytes, 1, 1, 0)) goto fail;
    for (uint32_t i = 0; i < d->ntextures; i++) {
        const gpu3d_texture_t *t = &d->texture[i];
        uint32_t tf = t->bgra ? VIRGL_FORMAT_B8G8R8A8_UNORM : VIRGL_FORMAT_R8G8B8A8_UNORM;
        uint32_t bytes = t->width * t->height * 4u;
        if (!vres_alloc(&tex[i], VIRGL_PIPE_TEXTURE_2D, tf, VIRGL_BIND_SAMPLER_VIEW,
                        t->width, t->height, 1, bytes, 0)) goto fail;
        for (uint32_t y = 0; y < t->height; y++)
            memcpy(tex[i].back + (size_t)y * (size_t)t->width * 4, t->data + (size_t)y * t->pitch, (size_t)t->width * 4);
        if (!virtgpu_transfer_3d(tex[i].id, false, t->width, t->height, 1, t->width * 4)) goto fail;
    }
    /* Shaders, surfaces and pipeline state. */
    uint32_t hv = obj_new(&objs, VIRGL_OBJ_SHADER), hp = obj_new(&objs, VIRGL_OBJ_SHADER);
    emit_shader(&b, hv, VIRGL_SHADER_VERTEX, vs_tgsi); emit_bind_shader(&b, hv, VIRGL_SHADER_VERTEX);
    emit_shader(&b, hp, VIRGL_SHADER_FRAGMENT, ps_tgsi); emit_bind_shader(&b, hp, VIRGL_SHADER_FRAGMENT);
    uint32_t cs = obj_new(&objs, VIRGL_OBJ_SURFACE);
    emit_surface(&b, cs, color.id, color_format);
    uint32_t ds = 0;
    if (need_depth) { ds = obj_new(&objs, VIRGL_OBJ_SURFACE); emit_surface(&b, ds, depth.id, VIRGL_FORMAT_Z32_FLOAT); }
    uint32_t ve = obj_new(&objs, VIRGL_OBJ_VERTEX_ELEMENTS);
    emit_vertex_elements(&b, ve, (int)d->input_slots); cmd_bind(&b, VIRGL_OBJ_VERTEX_ELEMENTS, ve);
    uint32_t rs = obj_new(&objs, VIRGL_OBJ_RASTERIZER); emit_rasterizer(&b, rs, d); cmd_bind(&b, VIRGL_OBJ_RASTERIZER, rs);
    uint32_t bl = obj_new(&objs, VIRGL_OBJ_BLEND); emit_blend(&b, bl, d); cmd_bind(&b, VIRGL_OBJ_BLEND, bl);
    uint32_t za = obj_new(&objs, VIRGL_OBJ_DSA); emit_dsa(&b, za, d); cmd_bind(&b, VIRGL_OBJ_DSA, za);
    uint32_t views[GPU3D_MAX_TEXTURES], samps[GPU3D_MAX_TEXTURES];
    for (uint32_t i = 0; i < d->ntextures; i++) {
        views[i] = obj_new(&objs, VIRGL_OBJ_SAMPLER_VIEW);
        samps[i] = obj_new(&objs, VIRGL_OBJ_SAMPLER_STATE);
        uint32_t tf = d->texture[i].bgra ? VIRGL_FORMAT_B8G8R8A8_UNORM : VIRGL_FORMAT_R8G8B8A8_UNORM;
        emit_sampler_view(&b, views[i], tex[i].id, tf);
        emit_sampler_state(&b, samps[i], &d->texture[i]);
    }
    if (d->ntextures) {
        cmd_hdr(&b, VIRGL_CCMD_SET_SAMPLER_VIEWS, 0, 2 + (int)d->ntextures);
        cmd_dw(&b, VIRGL_SHADER_FRAGMENT); cmd_dw(&b, 0);
        for (uint32_t i = 0; i < d->ntextures; i++) cmd_dw(&b, views[i]);
        cmd_hdr(&b, VIRGL_CCMD_BIND_SAMPLER_STATES, 0, 2 + (int)d->ntextures);
        cmd_dw(&b, VIRGL_SHADER_FRAGMENT); cmd_dw(&b, 0);
        for (uint32_t i = 0; i < d->ntextures; i++) cmd_dw(&b, samps[i]);
    }
    cmd_hdr(&b, VIRGL_CCMD_SET_FRAMEBUFFER_STATE, 0, 3);
    cmd_dw(&b, 1); cmd_dw(&b, ds); cmd_dw(&b, cs);
    float vx = (float)d->vx, vy_gl = (float)H - ((float)d->vy + (float)d->vh), vw = (float)d->vw, vh = (float)d->vh;
    cmd_hdr(&b, VIRGL_CCMD_SET_VIEWPORT_STATE, 0, 7);
    cmd_dw(&b, 0);
    cmd_f(&b, vw * 0.5f); cmd_f(&b, vh * 0.5f); cmd_f(&b, (d->maxz - d->minz) * 0.5f);
    cmd_f(&b, vx + vw * 0.5f); cmd_f(&b, vy_gl + vh * 0.5f); cmd_f(&b, (d->minz + d->maxz) * 0.5f);
    if (vinfo.max_const >= 0) emit_constants(&b, VIRGL_SHADER_VERTEX, vcb, vinfo.max_const + 1);
    if (pinfo.max_const >= 0) emit_constants(&b, VIRGL_SHADER_FRAGMENT, pcb, pinfo.max_const + 1);
    cmd_hdr(&b, VIRGL_CCMD_SET_VERTEX_BUFFERS, 0, 3);
    cmd_dw(&b, d->input_slots * 16u); cmd_dw(&b, 0); cmd_dw(&b, vbo.id);
    cmd_hdr(&b, VIRGL_CCMD_SET_INDEX_BUFFER, 0, 3);
    cmd_dw(&b, ibo.id); cmd_dw(&b, 2); cmd_dw(&b, 0);
    cmd_hdr(&b, VIRGL_CCMD_DRAW_VBO, 0, 12);
    cmd_dw(&b, 0); cmd_dw(&b, d->nindices); cmd_dw(&b, d->strip ? VIRGL_PRIM_TRIANGLE_STRIP : VIRGL_PRIM_TRIANGLES);
    cmd_dw(&b, 1); cmd_dw(&b, 1); cmd_dw(&b, 0); cmd_dw(&b, 0); cmd_dw(&b, 0); cmd_dw(&b, 0);
    cmd_dw(&b, 0); cmd_dw(&b, 0xFFFFFFFFu); cmd_dw(&b, 0);
    if (b.bad || !virtgpu_submit_3d(cmdbuf, (uint32_t)b.n * 4)) goto fail;
    submitted = true;
    /* Pull colour and depth back before touching the caller's buffers. */
    if (!virtgpu_transfer_3d(color.id, true, (uint32_t)W, (uint32_t)H, 1, (uint32_t)W * 4)) goto fail;
    if (need_depth && !virtgpu_transfer_3d(depth.id, true, (uint32_t)W, (uint32_t)H, 1, (uint32_t)W * 4)) goto fail;
    for (int y = 0; y < H; y++)
        memcpy(d->color + (size_t)y * d->color_pitch, color.back + (size_t)(H - 1 - y) * (size_t)W * 4, (size_t)W * 4);
    if (need_depth)
        for (int y = 0; y < H; y++)
            memcpy((uint8_t *)d->depth + (size_t)y * d->depth_pitch, depth.back + (size_t)(H - 1 - y) * (size_t)W * 4, (size_t)W * 4);
    done = true;
fail:
    /* Host object cleanup runs after readback so the draw is complete; resource
     * unrefs then release the guest backings. */
    if (submitted && objs.n) {
        b.n = 0; b.bad = false;
        for (int i = 0; i < objs.n; i++) cmd_destroy(&b, objs.o[i].type, objs.o[i].handle);
        if (!b.bad) virtgpu_submit_3d(cmdbuf, (uint32_t)b.n * 4);
    }
    vres_release(&color); vres_release(&depth); vres_release(&vbo); vres_release(&ibo);
    for (int i = 0; i < GPU3D_MAX_TEXTURES; i++) vres_release(&tex[i]);
    if (done) vg_draws++;
    return done;
}

#ifdef VIRGL_HOST_TEST
/* Host-only test hooks: exercise the real TGSI translator and sampler-state
 * encoder without a virtio-gpu transport. */
bool virgl_test_translate(const uint32_t *words, uint32_t nwords, bool vertex, int vw, int vh,
                          const float (*constants)[4], int nconstants, char *out_text, int out_cap);
int virgl_test_wrap(uint32_t d3d_address);
bool virgl_test_sampler(uint32_t *out, int cap, int *nwords, uint32_t handle, bool linear,
                        uint32_t address_u, uint32_t address_v, uint32_t border);
int virgl_test_ntemps(const uint32_t *words, uint32_t nwords, bool vertex, int vw, int vh,
                      const float (*constants)[4], int nconstants);
bool virgl_test_translate(const uint32_t *words, uint32_t nwords, bool vertex, int vw, int vh,
                          const float (*constants)[4], int nconstants, char *out_text, int out_cap) {
    if (!words || !out_text || out_cap <= 0) return false;
    out_text[0] = 0;
    if (nconstants < 0) nconstants = 0;
    if (nconstants > 256) nconstants = 256;
    float (*cbuf)[4] = kmalloc(256 * 16);
    if (!cbuf) return false;
    memset(cbuf, 0, 256 * 16);
    if (constants && nconstants) memcpy(cbuf, constants, (size_t)nconstants * 16);
    char *tmp = kmalloc(16384);
    if (!tmp) { kfree(cbuf); return false; }
    str_t t = { tmp, 0, 16384, false };
    tinfo_t ti;
    memset(&ti, 0, sizeof ti);
    bool ok = sm3_to_tgsi(words, nwords, vertex, vw, vh, cbuf, &t, &ti) && ti.ok && !t.bad;
    if (ok) {
        int i = 0;
        for (; tmp[i] && i < out_cap - 1; i++) out_text[i] = tmp[i];
        out_text[i] = 0;
    }
    kfree(tmp); kfree(cbuf);
    return ok;
}
int virgl_test_wrap(uint32_t d3d_address) { return map_pipe_wrap(d3d_address); }
bool virgl_test_sampler(uint32_t *out, int cap, int *nwords, uint32_t handle, bool linear,
                        uint32_t address_u, uint32_t address_v, uint32_t border) {
    if (!out || cap < 10) return false;
    gpu3d_texture_t t;
    memset(&t, 0, sizeof t);
    t.linear = linear; t.address_u = address_u; t.address_v = address_v; t.border = border;
    vcmd_t b = { out, 0, cap, false };
    emit_sampler_state(&b, handle, &t);
    if (b.bad) return false;
    if (nwords) *nwords = b.n;
    return true;
}
int virgl_test_ntemps(const uint32_t *words, uint32_t nwords, bool vertex, int vw, int vh,
                      const float (*constants)[4], int nconstants) {
    if (!words) return -1;
    if (nconstants < 0) nconstants = 0;
    if (nconstants > 256) nconstants = 256;
    float (*cbuf)[4] = kmalloc(256 * 16);
    if (!cbuf) return -1;
    memset(cbuf, 0, 256 * 16);
    if (constants && nconstants) memcpy(cbuf, constants, (size_t)nconstants * 16);
    char *tmp = kmalloc(16384);
    if (!tmp) { kfree(cbuf); return -1; }
    str_t t = { tmp, 0, 16384, false };
    tinfo_t ti;
    memset(&ti, 0, sizeof ti);
    bool ok = sm3_to_tgsi(words, nwords, vertex, vw, vh, cbuf, &t, &ti) && ti.ok && !t.bad;
    int n = ok ? ti.ntemps : -1;
    kfree(tmp); kfree(cbuf);
    return n;
}
#endif

const gpu3d_backend_t gpu3d_virgl_backend = {
    "VirtIO GPU virgl 3D", virgl_init, virgl_available, virgl_float_depth, virgl_completed_draws, virgl_draw
};
