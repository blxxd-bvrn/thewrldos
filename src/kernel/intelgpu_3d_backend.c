/* Intel Gen9 RCS 3D state encoder + minimal gpu3d_backend_t with 2D textures.
 *
 * Hardware note: the Gen9 RCS MOCS table is context state programmed by
 * intelgpu_cmd.c into page 1 of the 22-page LRC image (i915 skl_mocs_table,
 * canonical 0x600..0x980 LRIs). This backend encodes MOCS index 2 (WB) in
 * every 3D state structure using the Gen9 7-bit
 * MEMORY_OBJECT_CONTROL_STATE encoding (index << 1). Staging objects are
 * resident in the display-safe GGTT cache and reused across draws; they are
 * released only after a confirmed completion fence or pinned on failure.
 *
 * If intelgpu_cmd_submit_batch() returns false the GPU may still be reading
 * the staging objects (timeout/reset race), so those GTT objects are kept
 * pinned (intentionally not freed) and the backend enters a faulted state
 * until a later init() verifies the engine again. Caller buffers are never
 * modified unless submission completes. */
#include "kernel.h"
#include "gpu3d.h"
#include "intelgpu_3d_eu.h"
#include "intelgpu_internal.h"
#include "intelgpu_3d_backend.h"

/* ---------------- small helpers ---------------- */
static uint32_t fbits(float f) {
    union { float f; uint32_t u; } u;
    u.f = f;
    return u.u;
}
static bool set_why(char *why, size_t cap, const char *msg) {
    if (why && cap) snprintf(why, cap, "%s", msg);
    return false;
}
static bool contains(const char *s, const char *needle) {
    if (!s || !needle) return false;
    size_t n = strlen(needle);
    if (!n) return true;
    for (; *s; s++) {
        size_t i = 0;
        while (i < n && s[i] == needle[i]) i++;
        if (i == n) return true;
    }
    return false;
}

uint32_t intelgpu_3d_align64(uint32_t v) {
    return (v + 63u) & ~63u;
}
uint32_t intelgpu_3d_staging_pitch(uint32_t width) {
    uint64_t bytes = (uint64_t)width * 4u;
    if (bytes > 0xFFFFFFC0ull) return 0;
    return (uint32_t)((bytes + 63ull) & ~63ull);
}

/* ---------------- D3D -> Gen9 maps ---------------- */
bool intelgpu_3d_map_compare(uint32_t d3d_compare, uint32_t *gen9_compare) {
    if (!gen9_compare) return false;
    if (d3d_compare == 0u || d3d_compare == 8u) { *gen9_compare = INTELGPU_3D_CMP_ALWAYS; return true; }
    if (d3d_compare >= 1u && d3d_compare <= 7u) { *gen9_compare = d3d_compare; return true; }
    return false;
}
bool intelgpu_3d_map_blend_factor(uint32_t d3d, uint32_t *gen9) {
    static const uint8_t table[16] = {
        0,
        INTELGPU_3D_BLENDFACTOR_ZERO,              /* 1 D3DBLEND_ZERO */
        INTELGPU_3D_BLENDFACTOR_ONE,               /* 2 D3DBLEND_ONE */
        INTELGPU_3D_BLENDFACTOR_SRC_COLOR,         /* 3 */
        INTELGPU_3D_BLENDFACTOR_INV_SRC_COLOR,     /* 4 */
        INTELGPU_3D_BLENDFACTOR_SRC_ALPHA,         /* 5 */
        INTELGPU_3D_BLENDFACTOR_INV_SRC_ALPHA,     /* 6 */
        INTELGPU_3D_BLENDFACTOR_DST_ALPHA,         /* 7 */
        INTELGPU_3D_BLENDFACTOR_INV_DST_ALPHA,     /* 8 */
        INTELGPU_3D_BLENDFACTOR_DST_COLOR,         /* 9 */
        INTELGPU_3D_BLENDFACTOR_INV_DST_COLOR,     /* 10 */
        INTELGPU_3D_BLENDFACTOR_SRC_ALPHA_SAT,     /* 11 */
        INTELGPU_3D_BLENDFACTOR_SRC_ALPHA,         /* 12 BOTHSRCALPHA approximation */
        INTELGPU_3D_BLENDFACTOR_INV_SRC_ALPHA,     /* 13 BOTHINVSRCALPHA approximation */
        INTELGPU_3D_BLENDFACTOR_CONST_COLOR,       /* 14 BLENDFACTOR */
        INTELGPU_3D_BLENDFACTOR_INV_CONST_COLOR    /* 15 INVBLENDFACTOR */
    };
    if (!gen9 || d3d < 1u || d3d > 15u) return false;
    *gen9 = table[d3d];
    return true;
}
bool intelgpu_3d_map_blend_op(uint32_t d3d_op, uint32_t *gen9_op) {
    if (!gen9_op || d3d_op < 1u || d3d_op > 5u) return false;
    *gen9_op = d3d_op - 1u; /* ADD/SUBTRACT/REVSUBTRACT/MIN/MAX -> 0..4 */
    return true;
}

/* ---------------- packet writer ---------------- */
void intelgpu_3d_writer_init(intelgpu_3d_writer_t *w, uint32_t *words, uint32_t cap_words) {
    if (!w) return;
    w->words = words;
    w->cap = words ? cap_words : 0u;
    w->n = 0;
    w->error = (!words || !cap_words);
}
bool intelgpu_3d_writer_ok(const intelgpu_3d_writer_t *w) {
    return w && !w->error;
}
static void wput(intelgpu_3d_writer_t *w, uint32_t v) {
    if (!w || w->error) return;
    if (w->n >= w->cap) { w->error = true; return; }
    w->words[w->n++] = v;
}

/* ---------------- SM3 semantic / input scanner ---------------- */
static int sm3_rtype(uint32_t t) {
    return (int)(((t >> 28) & 7u) | ((t >> 8) & 24u));
}
static int sm3_idx(uint32_t t) { return (int)(t & 0x7FFu); }
enum { SMR_INPUT = 1, SMR_CONST = 2, SMR_OUTPUT = 6, SMR_COLOR = 8, SMO_DCL = 31, SMO_DEF = 81 };

typedef struct {
    bool vs_sem[INTELGPU_3D_MAX_SEMANTICS];
    bool ps_sem[INTELGPU_3D_MAX_SEMANTICS];
    bool sampler_decl[GPU3D_MAX_TEXTURES], sampler_used[GPU3D_MAX_TEXTURES];
    int max_input;
    int max_sampler;
} sm3_scan_t;

static bool scan_stage(const gpu3d_stage_t *stage, bool pixel, sm3_scan_t *scan,
                       uint8_t *sem_list, uint32_t *sem_count, char *why, size_t why_cap) {
    if (!stage || !stage->words || stage->nwords < 3) return set_why(why, why_cap, "malformed SM3 stream");
    const uint32_t *w = stage->words;
    uint32_t nw = stage->nwords;
    uint32_t pc = 1;
    while (pc + 1u < nw) {
        uint32_t t = w[pc];
        uint32_t op = t & 0xFFFFu;
        uint32_t n = (t >> 24) & 15u;
        if (op == 0xFFFFu) break;
        if (pc + 1u + n > nw - 1u) return set_why(why, why_cap, "truncated SM3 token");
        if (op == SMO_DCL) {
            if (n != 2u) return set_why(why, why_cap, "malformed SM3 DCL");
            uint32_t usage = w[pc + 1u];
            uint32_t d = w[pc + 2u];
            int rt = sm3_rtype(d), idx = sm3_idx(d);
            if (pixel) {
                if (rt == SMR_INPUT) {
                    if (idx < 0 || idx >= 16) return set_why(why, why_cap, "pixel input out of range");
                    int sem = (int)((usage >> 16) & 31u);
                    if (sem < 0 || sem >= (int)INTELGPU_3D_MAX_SEMANTICS)
                        return set_why(why, why_cap, "pixel input semantic out of range");
                    scan->ps_sem[sem] = true;
                } else if (rt == 10 /* SMR_SAMPLER */) {
                    if (idx < 0 || idx >= (int)GPU3D_MAX_TEXTURES)
                        return set_why(why, why_cap, "sampler index out of range");
                    if ((usage & 0x78000000u) != (2u << 27))
                        return set_why(why, why_cap, "unsupported sampler texture type");
                    scan->sampler_decl[idx] = true;
                } else if (rt != SMR_OUTPUT && rt != SMR_COLOR) {
                    return set_why(why, why_cap, "unsupported pixel DCL");
                }
            } else {
                if (rt == SMR_INPUT) {
                    if (idx < 0 || idx >= 16) return set_why(why, why_cap, "vertex input out of range");
                    if (idx > scan->max_input) scan->max_input = idx;
                } else if (rt == SMR_OUTPUT) {
                    if (idx < 0 || idx >= 16) return set_why(why, why_cap, "vertex output out of range");
                    if (idx != 0) {
                        int sem = (int)((usage >> 16) & 31u);
                        if (sem < 0 || sem >= (int)INTELGPU_3D_MAX_SEMANTICS)
                            return set_why(why, why_cap, "vertex output semantic out of range");
                        scan->vs_sem[sem] = true;
                    }
                } else {
                    return set_why(why, why_cap, "unsupported vertex DCL");
                }
            }
        } else if (op != SMO_DEF) {
            if (n < 1u) return set_why(why, why_cap, "malformed SM3 instruction");
            if (op == 66u /* SMO_TEX */ || op == 95u /* SMO_TEXL */) {
                if (!pixel) return set_why(why, why_cap, "vertex texture sampling unsupported");
                if (n != 3u || pc + 4u >= nw) return set_why(why, why_cap, "malformed SM3 TEX");
                uint32_t stok = w[pc + 3u];
                int slot = sm3_idx(stok);
                if (sm3_rtype(stok) != 10 /* SMR_SAMPLER */ || slot < 0 || slot >= (int)GPU3D_MAX_TEXTURES ||
                    !scan->sampler_decl[slot])
                    return set_why(why, why_cap, "undeclared sampler slot");
                scan->sampler_used[slot] = true;
                if (slot > scan->max_sampler) scan->max_sampler = slot;
            } else if (!pixel) {
                for (uint32_t i = 1u; i < n; i++) {
                    uint32_t src = w[pc + 1u + i];
                    if (sm3_rtype(src) == SMR_INPUT) {
                        int idx = sm3_idx(src);
                        if (idx < 0 || idx >= 16) return set_why(why, why_cap, "vertex input out of range");
                        if (idx > scan->max_input) scan->max_input = idx;
                    }
                }
            }
        }
        pc += 1u + n;
    }
    bool *used = pixel ? scan->ps_sem : scan->vs_sem;
    uint32_t cnt = 0;
    for (uint32_t i = 0; i < INTELGPU_3D_MAX_SEMANTICS; i++)
        if (used[i]) sem_list[cnt++] = (uint8_t)i;
    *sem_count = cnt;
    return true;
}

/* ---------------- draw validation ---------------- */
bool intelgpu_3d_validate_draw(const gpu3d_draw_t *d, char *why, size_t why_cap) {
    if (why && why_cap) why[0] = 0;
    if (!d) return set_why(why, why_cap, "null draw");
    if (d->ntextures > GPU3D_MAX_TEXTURES)
        return set_why(why, why_cap, "too many textures");
    for (uint32_t i = 0; i < d->ntextures; i++) {
        const gpu3d_texture_t *t = &d->texture[i];
        if (!t->data || !t->width || !t->height || t->width > 2048u || t->height > 2048u ||
            t->pitch < t->width * 4u)
            return set_why(why, why_cap, "invalid texture dimensions/pitch");
        if (t->address_u < 1u || t->address_u > 5u ||
            t->address_v < 1u || t->address_v > 5u)
            return set_why(why, why_cap, "unsupported texture address mode");
    }
    if (!d->color || !d->vertices || !d->indices) return set_why(why, why_cap, "missing buffer");
    if (!d->width || !d->height || d->width > INTELGPU_3D_MAX_DIM || d->height > INTELGPU_3D_MAX_DIM)
        return set_why(why, why_cap, "dimensions out of range");
    if (d->color_pitch < d->width * 4u) return set_why(why, why_cap, "color pitch too small");
    if (d->depth && d->depth_pitch < d->width * 4u) return set_why(why, why_cap, "depth pitch too small");
    if (!d->vs.words || !d->ps.words || !d->vs.nwords || !d->ps.nwords ||
        d->vs.nwords > 65536u || d->ps.nwords > 65536u)
        return set_why(why, why_cap, "missing or oversized shader stream");
    if (!d->input_slots || d->input_slots > INTELGPU_3D_MAX_INPUT_SLOTS)
        return set_why(why, why_cap, "input_slots out of range");
    if (!d->input_mask) return set_why(why, why_cap, "empty input_mask");
    if (((uint64_t)d->input_mask >> d->input_slots) != 0)
        return set_why(why, why_cap, "input_mask exceeds input_slots");
    if (!d->nvertices || d->nvertices > INTELGPU_3D_MAX_VERTICES)
        return set_why(why, why_cap, "nvertices out of range");
    if (d->nindices < 3u || d->nindices > INTELGPU_3D_MAX_INDICES)
        return set_why(why, why_cap, "nindices out of range");
    if (!d->strip && (d->nindices % 3u) != 0)
        return set_why(why, why_cap, "triangle list index count not a multiple of 3");
    if (!d->vw || !d->vh || d->vx > d->width || d->vy > d->height ||
        d->vw > d->width - d->vx || d->vh > d->height - d->vy)
        return set_why(why, why_cap, "viewport out of range");
    if (!(d->minz >= 0.0f && d->maxz <= 1.0f && d->minz <= d->maxz))
        return set_why(why, why_cap, "invalid depth range");
    if (d->depth_func > 8u) return set_why(why, why_cap, "invalid depth compare");
    if (d->cull < 1u || d->cull > 3u) return set_why(why, why_cap, "invalid cull mode");
    if (d->color_mask > 15u) return set_why(why, why_cap, "invalid color mask");
    if (d->blend) {
        uint32_t tmp;
        if (!intelgpu_3d_map_blend_factor(d->src_blend, &tmp) ||
            !intelgpu_3d_map_blend_factor(d->dst_blend, &tmp) ||
            !intelgpu_3d_map_blend_factor(d->src_alpha, &tmp) ||
            !intelgpu_3d_map_blend_factor(d->dst_alpha, &tmp) ||
            !intelgpu_3d_map_blend_op(d->blend_op, &tmp) ||
            !intelgpu_3d_map_blend_op(d->alpha_op, &tmp))
            return set_why(why, why_cap, "invalid blend state");
    }
    for (uint32_t i = 0; i < d->nindices; i++)
        if (d->indices[i] >= d->nvertices) return set_why(why, why_cap, "index out of range");
    if (d->depth) {
        for (uint32_t y = 0; y < d->height; y++) {
            const float *z = (const float *)(const void *)((const uint8_t *)d->depth +
                               (size_t)y * d->depth_pitch);
            for (uint32_t x = 0; x < d->width; x++)
                if (!(z[x] >= 0.0f && z[x] <= 1.0f))
                    return set_why(why, why_cap, "depth value outside 0..1");
        }
    }
    return true;
}

/* ---------------- shader compile / metadata / packing ---------------- */
bool intelgpu_3d_compile_program(const gpu3d_draw_t *d,
                                 uint32_t *vs_words, uint32_t vs_cap_words,
                                 uint32_t *ps_words, uint32_t ps_cap_words,
                                 intelgpu_3d_program_t *prog,
                                 char *why, size_t why_cap) {
    if (why && why_cap) why[0] = 0;
    if (!d || !vs_words || !vs_cap_words || !ps_words || !ps_cap_words || !prog)
        return set_why(why, why_cap, "invalid compile arguments");
    memset(prog, 0, sizeof *prog);
    if (!d->vw || !d->vh) return set_why(why, why_cap, "zero viewport");
    if (!d->input_slots || d->input_slots > INTELGPU_3D_MAX_INPUT_SLOTS)
        return set_why(why, why_cap, "input_slots out of range");
    float viewport_consts[2];
    viewport_consts[0] = 1.0f / (float)d->vw;
    viewport_consts[1] = 1.0f / (float)d->vh;

    uint32_t vs_nw = 0, ps_nw = 0;
    intelgpu_eu_meta_t vs_meta, ps_meta;
    if (!intelgpu_eu_compile(&d->vs, false, viewport_consts, vs_words, vs_cap_words,
                             &vs_nw, &vs_meta, why, why_cap))
        return false;
    if (!intelgpu_eu_compile(&d->ps, true, viewport_consts, ps_words, ps_cap_words,
                             &ps_nw, &ps_meta, why, why_cap))
        return false;
    if (!vs_nw || !ps_nw) return set_why(why, why_cap, "empty compiled kernel");

    sm3_scan_t scan;
    memset(&scan, 0, sizeof scan);
    scan.max_input = -1;
    scan.max_sampler = -1;
    uint32_t vs_var_cnt = 0, ps_var_cnt = 0;
    if (!scan_stage(&d->vs, false, &scan, prog->vs_varying_semantics, &vs_var_cnt, why, why_cap))
        return false;
    if (!scan_stage(&d->ps, true, &scan, prog->ps_varying_semantics, &ps_var_cnt, why, why_cap))
        return false;
    if (scan.max_input >= (int)d->input_slots)
        return set_why(why, why_cap, "vertex shader input exceeds draw input_slots");
    if (scan.max_sampler >= (int)d->ntextures)
        return set_why(why, why_cap, "pixel shader sampler exceeds draw textures");

    uint32_t vs_bytes = vs_nw * 4u;
    uint32_t ps_bytes = ps_nw * 4u;
    if (vs_bytes > 0x3FFFFFC0u || ps_bytes > 0x3FFFFFC0u)
        return set_why(why, why_cap, "shader too large");
    prog->vs_kernel_offset = 0u;
    prog->vs_nwords = vs_nw;
    prog->ps_nwords = ps_nw;
    prog->vs_bytes = vs_bytes;
    prog->ps_bytes = ps_bytes;
    prog->vs_padded_bytes = intelgpu_3d_align64(vs_bytes);
    prog->ps_padded_bytes = intelgpu_3d_align64(ps_bytes);
    prog->ps_kernel_offset = prog->vs_padded_bytes;
    prog->shader_buffer_bytes = prog->ps_kernel_offset + prog->ps_padded_bytes;
    prog->vs_meta = vs_meta;
    prog->ps_meta = ps_meta;
    prog->vs_constants_supplied = d->vs.nconstants;
    prog->ps_constants_supplied = d->ps.nconstants;
    prog->vs_constant_rows = MAX(vs_meta.constant_rows, vs_meta.constant_rows_used);
    prog->ps_constant_rows = MAX(ps_meta.constant_rows, ps_meta.constant_rows_used);
    prog->vs_input_slots = (scan.max_input >= 0) ? (uint32_t)scan.max_input + 1u : 0u;
    prog->vs_declared_inputs = vs_meta.input_count;
    prog->vs_varying_count = vs_var_cnt;
    prog->ps_varying_count = ps_var_cnt;
    prog->vs_sbe_read_offset = 1u;
    prog->vs_sbe_read_length = vs_var_cnt ? (vs_var_cnt + 1u) / 2u : 0u;
    prog->ps_sampler_count = ps_meta.sampler_count;
    prog->ps_sampler_max = ps_meta.max_sampler;
    prog->has_varyings = (vs_var_cnt != 0u || ps_var_cnt != 0u);

    uint32_t max_source = 0;
    bool have_source = false;
    for (uint32_t i = 0; i < ps_var_cnt; i++) {
        uint8_t sem = prog->ps_varying_semantics[i];
        int found = -1;
        for (uint32_t k = 0; k < vs_var_cnt; k++)
            if (prog->vs_varying_semantics[k] == sem) { found = (int)k; break; }
        if (found < 0)
            return set_why(why, why_cap, "pixel shader input semantic not produced by vertex shader");
        prog->ps_semantic_vs_slot[i] = (uint8_t)found;
        if (!have_source || (uint32_t)found > max_source) max_source = (uint32_t)found;
        have_source = true;
    }
    prog->ps_sbe_max_source = have_source ? max_source : 0u;
    prog->ps_sbe_read_length = have_source ? (max_source + 2u) / 2u : 0u;
    if (prog->ps_sbe_read_length > 31u || prog->vs_sbe_read_length > 31u)
        return set_why(why, why_cap, "shader varying count out of range");
    return true;
}

bool intelgpu_3d_pack_shader_code(const intelgpu_3d_program_t *prog,
                                  const uint32_t *vs_words, const uint32_t *ps_words,
                                  void *dst, uint32_t dst_bytes) {
    if (!prog || !vs_words || !ps_words || !dst) return false;
    if (prog->shader_buffer_bytes > dst_bytes) return false;
    if ((prog->vs_kernel_offset & 63u) || (prog->ps_kernel_offset & 63u)) return false;
    if (prog->vs_bytes > prog->vs_padded_bytes || prog->ps_bytes > prog->ps_padded_bytes) return false;
    if (prog->vs_kernel_offset + prog->vs_bytes > dst_bytes) return false;
    if (prog->ps_kernel_offset + prog->ps_bytes > dst_bytes) return false;
    uint8_t *out = (uint8_t *)dst;
    memset(out, 0, prog->shader_buffer_bytes);
    memcpy(out + prog->vs_kernel_offset, vs_words, prog->vs_bytes);
    memcpy(out + prog->ps_kernel_offset, ps_words, prog->ps_bytes);
    return true;
}

void intelgpu_3d_desc_from_draw(const gpu3d_draw_t *d, const intelgpu_3d_program_t *prog,
                                intelgpu_3d_state_desc_t *desc) {
    if (!desc) return;
    memset(desc, 0, sizeof *desc);
    if (!d) return;
    desc->width = d->width;
    desc->height = d->height;
    desc->color_pitch = intelgpu_3d_staging_pitch(d->width);
    desc->depth_pitch = d->depth ? intelgpu_3d_staging_pitch(d->width) : 0u;
    desc->vx = d->vx; desc->vy = d->vy; desc->vw = d->vw; desc->vh = d->vh;
    desc->minz = d->minz; desc->maxz = d->maxz;
    desc->has_depth = (d->depth != NULL);
    desc->depth_test = desc->has_depth && d->depth_test;
    desc->depth_write = desc->has_depth && d->depth_write;
    desc->bgra = d->bgra;
    desc->blend = d->blend;
    desc->strip = d->strip;
    desc->front_ccw = d->front_ccw;
    desc->depth_func = d->depth_func;
    desc->cull = d->cull;
    desc->color_mask = d->color_mask & 15u;
    desc->src_blend = d->src_blend; desc->dst_blend = d->dst_blend; desc->blend_op = d->blend_op;
    desc->src_alpha = d->src_alpha; desc->dst_alpha = d->dst_alpha; desc->alpha_op = d->alpha_op;
    desc->input_slots = d->input_slots;
    desc->nvertices = d->nvertices;
    desc->nindices = d->nindices;
    desc->ntextures = d->ntextures > GPU3D_MAX_TEXTURES ? GPU3D_MAX_TEXTURES : d->ntextures;
    for (uint32_t i = 0; i < desc->ntextures; i++) {
        const gpu3d_texture_t *t = &d->texture[i];
        intelgpu_3d_texture_desc_t *td = &desc->texture[i];
        td->width = t->width;
        td->height = t->height;
        td->pitch = intelgpu_3d_staging_pitch(t->width);
        td->format = t->bgra ? INTELGPU_3D_FMT_B8G8R8A8_UNORM
                             : INTELGPU_3D_FMT_R8G8B8A8_UNORM;
        td->address_u = t->address_u;
        td->address_v = t->address_v;
        td->border = t->border;
        td->linear = t->linear;
        td->bgra = t->bgra;
    }
    if (prog) desc->prog = *prog;
}

/* ---------------- memory structure builders ---------------- */
void intelgpu_3d_build_render_surface_state(intelgpu_3d_render_surface_state_t *s,
                                            uint32_t va, uint32_t width, uint32_t height,
                                            uint32_t pitch_bytes, uint32_t format,
                                            uint32_t mocs_index) {
    if (!s) return;
    memset(s, 0, sizeof *s);
    uint32_t w = width ? width - 1u : 0u;
    uint32_t h = height ? height - 1u : 0u;
    uint32_t pitch = pitch_bytes ? pitch_bytes - 1u : 0u;
    uint32_t mocs = INTELGPU_3D_MOCS_FIELD(mocs_index);
    uint32_t qpitch = ((height + 3u) & ~3u) >> 2;
    s->dw[0] = (INTELGPU_3D_CMD_SURFTYPE_2D << 29) |
               ((format & 0x3FFu) << 18) |
               (1u << 16) |       /* VALIGN_4 */
               (1u << 14) |       /* HALIGN_4 */
               (1u << 8);         /* RenderCacheReadWriteMode = read-write */
    s->dw[1] = (qpitch & 0x7FFFu) | ((mocs & 0x7Fu) << 24);
    s->dw[2] = (w & 0x3FFFu) | ((h & 0x3FFFu) << 16);
    s->dw[3] = (pitch & 0x3FFFFu);
    s->dw[4] = 0;
    s->dw[5] = 0;
    s->dw[6] = 0;
    s->dw[7] = (7u << 16) | (6u << 19) | (5u << 22) | (4u << 25); /* SCS = RGBA */
    s->dw[8] = va;
    s->dw[9] = 0;
}
void intelgpu_3d_build_texture_surface_state(intelgpu_3d_render_surface_state_t *s,
                                             uint32_t va, uint32_t width, uint32_t height,
                                             uint32_t pitch_bytes, uint32_t format,
                                             uint32_t mocs_index) {
    if (!s) return;
    memset(s, 0, sizeof *s);
    uint32_t w = width ? width - 1u : 0u;
    uint32_t h = height ? height - 1u : 0u;
    uint32_t pitch = pitch_bytes ? pitch_bytes - 1u : 0u;
    uint32_t mocs = INTELGPU_3D_MOCS_FIELD(mocs_index);
    uint32_t qpitch = ((height + 3u) & ~3u) >> 2;
    /* Sampled 2D linear surface: RenderCacheReadWriteMode=0 (write-only cache),
     * TileMode=linear, VALIGN_4/HALIGN_4, SurfaceArray=1, SurfaceType=2D. */
    s->dw[0] = (INTELGPU_3D_CMD_SURFTYPE_2D << 29) |
               (1u << 28) |                 /* SurfaceArray for 2D */
               ((format & 0x3FFu) << 18) |
               (1u << 16) |                 /* VALIGN_4 */
               (1u << 14);                  /* HALIGN_4 */
    s->dw[1] = (qpitch & 0x7FFFu) | ((mocs & 0x7Fu) << 24);
    s->dw[2] = (w & 0x3FFFu) | ((h & 0x3FFFu) << 16);
    s->dw[3] = (pitch & 0x3FFFFu);
    s->dw[7] = (7u << 16) | (6u << 19) | (5u << 22) | (4u << 25); /* SCS = RGBA */
    s->dw[8] = va;
    s->dw[9] = 0;
}
void intelgpu_3d_build_binding_table_entry(intelgpu_3d_binding_table_state_t *e,
                                           uint32_t surface_state_offset) {
    if (!e) return;
    e->dw[0] = surface_state_offset & 0xFFFFFFC0u;
}
static uint32_t sampler_tcm(uint32_t d3d_address) {
    switch (d3d_address) {
    case 1u: return 0u;   /* D3D WRAP -> TCM WRAP */
    case 2u: return 1u;   /* D3D MIRROR -> TCM MIRROR */
    case 3u: return 2u;   /* D3D CLAMP -> TCM CLAMP */
    case 4u: return 4u;   /* D3D BORDER -> TCM CLAMP_BORDER */
    case 5u: return 5u;   /* D3D MIRROR_ONCE -> TCM MIRROR_ONCE */
    default: return 2u;   /* rejected in validation; fall back to clamp */
    }
}
void intelgpu_3d_build_sampler_state_border(intelgpu_3d_sampler_state_t *s, bool linear,
                                            uint32_t address_u, uint32_t address_v,
                                            uint32_t border_color_offset) {
    if (!s) return;
    memset(s, 0, sizeof *s);
    uint32_t filter = linear ? ((1u << 14) | (1u << 17)) : 0u;
    uint32_t rounding = linear ? (0x3Fu << 13) : 0u;
    s->dw[0] = (2u << 27) | filter;   /* LOD pre-clamp OGL, border mode OGL; filters */
    s->dw[1] = 0;                     /* Min/Max LOD = 0 (single level) */
    /* Border Color Pointer is DynamicStateOffset[23:6] stored in bits 23:6. */
    s->dw[2] = border_color_offset
                   ? (((border_color_offset >> 6) & 0x3FFFFu) << 6)
                   : 0u;
    s->dw[3] = 2u |                   /* TCZ = CLAMP */
               (sampler_tcm(address_v) << 3) |
               (sampler_tcm(address_u) << 6) |
               rounding;
}
void intelgpu_3d_build_sampler_state(intelgpu_3d_sampler_state_t *s, bool linear,
                                     uint32_t address_u, uint32_t address_v) {
    intelgpu_3d_build_sampler_state_border(s, linear, address_u, address_v, 0u);
}
void intelgpu_3d_build_border_color_state(intelgpu_3d_border_color_state_t *s,
                                          uint32_t packed_argb) {
    if (!s) return;
    /* Gen9 OGL border mode uses four 32-bit floats (RGBA order) for UNORM
     * sampled formats; packed_argb is A<<24|R<<16|G<<8|B (D3DCOLOR order). */
    s->dw[0] = fbits((float)((packed_argb >> 16) & 0xFFu) / 255.0f);
    s->dw[1] = fbits((float)((packed_argb >> 8) & 0xFFu) / 255.0f);
    s->dw[2] = fbits((float)(packed_argb & 0xFFu) / 255.0f);
    s->dw[3] = fbits((float)((packed_argb >> 24) & 0xFFu) / 255.0f);
}
void intelgpu_3d_build_sampler_state_disabled(intelgpu_3d_sampler_state_t *s) {
    if (!s) return;
    memset(s, 0, sizeof *s);
    s->dw[0] = 0x80000000u; /* Sampler Disable */
}
void intelgpu_3d_build_blend_state(intelgpu_3d_blend_state_t *s, bool blend,
                                   uint32_t src_factor, uint32_t dst_factor,
                                   uint32_t color_op, uint32_t src_alpha_factor,
                                   uint32_t dst_alpha_factor, uint32_t alpha_op,
                                   bool independent_alpha, uint32_t color_mask) {
    if (!s) return;
    memset(s, 0, sizeof *s);
    uint32_t wd = 0;
    if (!(color_mask & 1u)) wd |= 1u << 2; /* Write Disable Red */
    if (!(color_mask & 2u)) wd |= 1u << 1; /* Write Disable Green */
    if (!(color_mask & 4u)) wd |= 1u << 0; /* Write Disable Blue */
    if (!(color_mask & 8u)) wd |= 1u << 3; /* Write Disable Alpha */
    s->dw[0] = independent_alpha ? (1u << 30) : 0u;
    s->dw[1] = wd |
               ((alpha_op & 7u) << 5) |
               ((dst_alpha_factor & 31u) << 8) |
               ((src_alpha_factor & 31u) << 13) |
               ((color_op & 7u) << 18) |
               ((dst_factor & 31u) << 21) |
               ((src_factor & 31u) << 26) |
               (blend ? (1u << 31) : 0u);
    s->dw[2] = 0;
}
void intelgpu_3d_build_color_calc_state(intelgpu_3d_color_calc_state_t *s) {
    if (!s) return;
    memset(s, 0, sizeof *s);
}
void intelgpu_3d_build_sf_clip_viewport(intelgpu_3d_sf_clip_viewport_t *s,
                                        uint32_t vx, uint32_t vy, uint32_t vw, uint32_t vh,
                                        float minz, float maxz) {
    if (!s) return;
    memset(s, 0, sizeof *s);
    s->dw[0] = fbits((float)vw * 0.5f);
    s->dw[1] = fbits(-((float)vh * 0.5f)); /* Y-flipped D3D viewport */
    s->dw[2] = fbits(maxz - minz);
    s->dw[3] = fbits((float)vx + (float)vw * 0.5f);
    s->dw[4] = fbits((float)vy + (float)vh * 0.5f);
    s->dw[5] = fbits(minz);
    s->dw[8] = fbits(-1.0f);
    s->dw[9] = fbits(1.0f);
    s->dw[10] = fbits(-1.0f);
    s->dw[11] = fbits(1.0f);
    s->dw[12] = fbits((float)vx);
    s->dw[13] = fbits((float)(vx + vw - 1u));
    s->dw[14] = fbits((float)vy);
    s->dw[15] = fbits((float)(vy + vh - 1u));
}
void intelgpu_3d_build_scissor_rect(intelgpu_3d_scissor_rect_t *s,
                                    uint32_t xmin, uint32_t ymin, uint32_t xmax, uint32_t ymax) {
    if (!s) return;
    s->dw[0] = (xmin & 0xFFFFu) | ((ymin & 0xFFFFu) << 16);
    s->dw[1] = (xmax & 0xFFFFu) | ((ymax & 0xFFFFu) << 16);
}
void intelgpu_3d_build_cc_viewport(intelgpu_3d_cc_viewport_t *s, float minz, float maxz) {
    if (!s) return;
    s->dw[0] = fbits(minz);
    s->dw[1] = fbits(maxz);
}

/* ---------------- packet builders ---------------- */
void intelgpu_3d_emit_pipe_control(intelgpu_3d_writer_t *w, uint32_t flags,
                                   uint32_t addr_lo, uint32_t addr_hi,
                                   uint32_t imm_lo, uint32_t imm_hi) {
    wput(w, INTELGPU_3D_CMD_PIPE_CONTROL);
    wput(w, flags);
    wput(w, addr_lo);
    wput(w, addr_hi & 0xFFFFu);
    wput(w, imm_lo);
    wput(w, imm_hi);
}
void intelgpu_3d_emit_pipeline_select(intelgpu_3d_writer_t *w) {
    wput(w, INTELGPU_3D_CMD_PIPELINE_SELECT);
}
void intelgpu_3d_emit_state_base_address(intelgpu_3d_writer_t *w,
                                         const intelgpu_3d_state_base_t *s) {
    if (!s) { if (w) w->error = true; return; }
    uint32_t m = INTELGPU_3D_MOCS_FIELD(s->mocs_index);
    wput(w, INTELGPU_3D_CMD_STATE_BASE_ADDRESS);
    wput(w, (s->general_va & 0xFFFFF000u) | 1u | (m << 4)); wput(w, 0);
    wput(w, (m & 0x7Fu) << 16); /* StatelessDataPortAccessMOCS */
    wput(w, (s->surface_va & 0xFFFFF000u) | 1u | (m << 4)); wput(w, 0);
    wput(w, (s->dynamic_va & 0xFFFFF000u) | 1u | (m << 4)); wput(w, 0);
    wput(w, (s->indirect_va & 0xFFFFF000u) | 1u | (m << 4)); wput(w, 0);
    wput(w, (s->instruction_va & 0xFFFFF000u) | 1u | (m << 4)); wput(w, 0);
    wput(w, 1u | ((s->general_pages & 0xFFFFFu) << 12));
    wput(w, 1u | ((s->dynamic_pages & 0xFFFFFu) << 12));
    wput(w, 1u | ((s->indirect_pages & 0xFFFFFu) << 12));
    wput(w, 1u | ((s->instruction_pages & 0xFFFFFu) << 12));
    wput(w, 1u | (m << 4)); wput(w, 0); /* bindless base (disabled) */
    wput(w, 0);                          /* bindless surface state size */
}
static void emit_urb(intelgpu_3d_writer_t *w, uint32_t header, uint32_t entries,
                     uint32_t alloc_chunks, uint32_t start_addr) {
    wput(w, header);
    uint32_t alloc = alloc_chunks ? (alloc_chunks - 1u) : 0u;
    wput(w, (entries & 0xFFFFu) | ((alloc & 0x1FFu) << 16) | ((start_addr & 0x7Fu) << 25));
}
void intelgpu_3d_emit_urb_vs(intelgpu_3d_writer_t *w, uint32_t entries,
                             uint32_t alloc_chunks, uint32_t start_addr) {
    emit_urb(w, INTELGPU_3D_CMD_3DSTATE_URB_VS, entries, alloc_chunks, start_addr);
}
void intelgpu_3d_emit_urb_hs(intelgpu_3d_writer_t *w, uint32_t entries,
                             uint32_t alloc_chunks, uint32_t start_addr) {
    emit_urb(w, INTELGPU_3D_CMD_3DSTATE_URB_HS, entries, alloc_chunks, start_addr);
}
void intelgpu_3d_emit_urb_ds(intelgpu_3d_writer_t *w, uint32_t entries,
                             uint32_t alloc_chunks, uint32_t start_addr) {
    emit_urb(w, INTELGPU_3D_CMD_3DSTATE_URB_DS, entries, alloc_chunks, start_addr);
}
void intelgpu_3d_emit_urb_gs(intelgpu_3d_writer_t *w, uint32_t entries,
                             uint32_t alloc_chunks, uint32_t start_addr) {
    emit_urb(w, INTELGPU_3D_CMD_3DSTATE_URB_GS, entries, alloc_chunks, start_addr);
}
void intelgpu_3d_emit_vf(intelgpu_3d_writer_t *w) {
    wput(w, INTELGPU_3D_CMD_3DSTATE_VF);
    wput(w, 0);
}
void intelgpu_3d_emit_vf_topology(intelgpu_3d_writer_t *w, uint32_t topology) {
    wput(w, INTELGPU_3D_CMD_3DSTATE_VF_TOPOLOGY);
    wput(w, topology & 0x3Fu);
}
void intelgpu_3d_emit_vf_instancing(intelgpu_3d_writer_t *w, uint32_t element,
                                    bool enable, uint32_t step_rate) {
    wput(w, INTELGPU_3D_CMD_3DSTATE_VF_INSTANCING);
    wput(w, (element & 0x3Fu) | (enable ? (1u << 8) : 0u));
    wput(w, step_rate);
}
void intelgpu_3d_emit_vf_sgvs(intelgpu_3d_writer_t *w) {
    wput(w, INTELGPU_3D_CMD_3DSTATE_VF_SGVS);
    wput(w, 0);
}
void intelgpu_3d_emit_vertex_buffers(intelgpu_3d_writer_t *w,
                                     const intelgpu_3d_vertex_buffer_t *vbs, uint32_t count) {
    if (!vbs || !count || count > INTELGPU_3D_MAX_INPUT_SLOTS) { if (w) w->error = true; return; }
    wput(w, INTELGPU_3D_CMD_3DSTATE_VERTEX_BUFFERS | ((4u * count - 1u) & 0xFFu));
    for (uint32_t i = 0; i < count; i++) {
        const intelgpu_3d_vertex_buffer_t *vb = &vbs[i];
        uint32_t m = INTELGPU_3D_MOCS_FIELD(vb->mocs_index);
        wput(w, (vb->pitch & 0xFFFu) | ((m & 0x7Fu) << 16) | ((vb->index & 0x3Fu) << 26));
        wput(w, vb->va);
        wput(w, 0);
        wput(w, vb->size);
    }
}
void intelgpu_3d_emit_vertex_elements(intelgpu_3d_writer_t *w,
                                      const intelgpu_3d_vertex_element_t *els, uint32_t count) {
    if (!els || !count || count > INTELGPU_3D_MAX_INPUT_SLOTS) { if (w) w->error = true; return; }
    wput(w, INTELGPU_3D_CMD_3DSTATE_VERTEX_ELEMENTS | ((2u * count - 1u) & 0xFFu));
    for (uint32_t i = 0; i < count; i++) {
        const intelgpu_3d_vertex_element_t *el = &els[i];
        wput(w, (el->source_offset & 0xFFFu) | ((el->format & 0x1FFu) << 16) |
                (1u << 25) | ((el->buffer_index & 0x3Fu) << 26));
        wput(w, ((el->comp[0] & 7u) << 28) | ((el->comp[1] & 7u) << 24) |
                ((el->comp[2] & 7u) << 20) | ((el->comp[3] & 7u) << 16));
    }
}
void intelgpu_3d_emit_index_buffer(intelgpu_3d_writer_t *w, uint32_t va,
                                   uint32_t size_bytes, uint32_t format,
                                   uint32_t mocs_index) {
    wput(w, INTELGPU_3D_CMD_3DSTATE_INDEX_BUFFER);
    wput(w, (INTELGPU_3D_MOCS_FIELD(mocs_index) & 0x7Fu) | ((format & 3u) << 8));
    wput(w, va);
    wput(w, 0);
    wput(w, size_bytes);
}
void intelgpu_3d_emit_vs(intelgpu_3d_writer_t *w, const intelgpu_3d_vs_state_t *s) {
    if (!s) { if (w) w->error = true; return; }
    wput(w, INTELGPU_3D_CMD_3DSTATE_VS);
    wput(w, s->kernel_offset & 0xFFFFFFC0u);
    wput(w, 0);
    wput(w, (s->binding_table_count & 0xFFu) << 18);
    wput(w, 0); /* scratch space base low */
    wput(w, 0); /* scratch space base high */
    wput(w, ((s->urb_read_offset & 0x3Fu) << 4) |
            ((s->urb_read_length & 0x3Fu) << 11) |
            ((s->urb_grf_start & 0x1Fu) << 20));
    wput(w, (s->enable ? 1u : 0u) | (s->simd8 ? (1u << 2) : 0u) |
            ((s->max_threads & 0x1FFu) << 23));
    wput(w, ((s->urb_output_length & 0x1Fu) << 16) |
            ((s->urb_output_offset & 0x3Fu) << 21));
}
void intelgpu_3d_emit_ps(intelgpu_3d_writer_t *w, const intelgpu_3d_ps_state_t *s) {
    if (!s) { if (w) w->error = true; return; }
    uint32_t sampler_bucket = (s->sampler_count + 3u) / 4u;
    if (sampler_bucket > 4u) sampler_bucket = 4u;
    wput(w, INTELGPU_3D_CMD_3DSTATE_PS);
    wput(w, s->kernel_offset & 0xFFFFFFC0u);
    wput(w, 0);
    wput(w, ((s->binding_table_count & 0xFFu) << 18) | ((sampler_bucket & 7u) << 27));
    wput(w, 0);
    wput(w, 0);
    wput(w, 1u | ((s->max_threads & 0x1FFu) << 23)); /* 8 pixel dispatch */
    wput(w, (s->setup_grf_start & 0x7Fu) << 16);      /* setup data 0 */
    wput(w, 0);
    wput(w, 0);
    wput(w, 0);
    wput(w, 0);
}
void intelgpu_3d_emit_ps_extra(intelgpu_3d_writer_t *w, bool attribute_enable) {
    wput(w, INTELGPU_3D_CMD_3DSTATE_PS_EXTRA);
    wput(w, (1u << 31) | (attribute_enable ? (1u << 8) : 0u));
}
void intelgpu_3d_emit_ps_blend(intelgpu_3d_writer_t *w, bool blend,
                               uint32_t src_factor, uint32_t dst_factor,
                               uint32_t src_alpha_factor, uint32_t dst_alpha_factor,
                               bool independent_alpha) {
    wput(w, INTELGPU_3D_CMD_3DSTATE_PS_BLEND);
    wput(w, (1u << 30) |
            (blend ? (1u << 29) : 0u) |
            ((src_alpha_factor & 31u) << 24) |
            ((dst_alpha_factor & 31u) << 19) |
            ((src_factor & 31u) << 14) |
            ((dst_factor & 31u) << 9) |
            (independent_alpha ? (1u << 7) : 0u));
}
void intelgpu_3d_emit_wm(intelgpu_3d_writer_t *w, uint32_t bary_interp_mode) {
    wput(w, INTELGPU_3D_CMD_3DSTATE_WM);
    wput(w, ((bary_interp_mode & 0x3Fu) << 11) | (1u << 2)); /* upper-right rule */
}
void intelgpu_3d_emit_sf(intelgpu_3d_writer_t *w) {
    wput(w, INTELGPU_3D_CMD_3DSTATE_SF);
    wput(w, 1u << 1); /* ViewportTransformEnable */
    wput(w, 0);
    wput(w, 0);
}
void intelgpu_3d_emit_clip(intelgpu_3d_writer_t *w, bool d3d_api_mode) {
    wput(w, INTELGPU_3D_CMD_3DSTATE_CLIP);
    wput(w, 0);
    wput(w, (1u << 26) | (1u << 28) | (d3d_api_mode ? (1u << 30) : 0u) | (1u << 31));
    wput(w, 0);
}
void intelgpu_3d_emit_sbe(intelgpu_3d_writer_t *w, uint32_t num_attrs,
                          uint32_t read_offset, uint32_t read_length) {
    wput(w, INTELGPU_3D_CMD_3DSTATE_SBE);
    wput(w, ((read_offset & 0x3Fu) << 5) |
            ((read_length & 0x1Fu) << 11) |
            (1u << 21) | /* AttributeSwizzleEnable */
            ((num_attrs & 0x3Fu) << 22) |
            (1u << 28) | (1u << 29));
    wput(w, 0);
    wput(w, 0);
    wput(w, 0xFFFFFFFFu); /* ActiveComponentFormat all XYZW */
    wput(w, 0xFFFFFFFFu);
}
void intelgpu_3d_emit_sbe_swiz(intelgpu_3d_writer_t *w,
                               const uint8_t *source_attrs, uint32_t num_attrs) {
    wput(w, INTELGPU_3D_CMD_3DSTATE_SBE_SWIZ);
    for (uint32_t i = 0; i < 8; i++) {
        uint32_t a = i * 2u, b = a + 1u;
        uint32_t lo = (source_attrs && a < num_attrs) ? (source_attrs[a] & 0x1Fu) : 0u;
        uint32_t hi = (source_attrs && b < num_attrs) ? ((source_attrs[b] & 0x1Fu) << 16) : 0u;
        wput(w, lo | hi);
    }
    wput(w, 0);
    wput(w, 0);
}
void intelgpu_3d_emit_raster(intelgpu_3d_writer_t *w, uint32_t cull_mode,
                             bool front_ccw) {
    wput(w, INTELGPU_3D_CMD_3DSTATE_RASTER);
    wput(w, (1u << 0) |  /* ViewportZNearClipTestEnable */
            (1u << 1) |  /* ScissorRectangleEnable */
            (1u << 12) | /* DXMultisampleRasterizationEnable */
            ((cull_mode & 3u) << 16) |
            ((front_ccw ? 1u : 0u) << 21) |
            (2u << 22) | /* API mode DX10.1+ */
            (1u << 26)); /* ViewportZFarClipTestEnable */
    wput(w, 0);
    wput(w, 0);
    wput(w, 0);
}
void intelgpu_3d_emit_multisample(intelgpu_3d_writer_t *w) {
    wput(w, INTELGPU_3D_CMD_3DSTATE_MULTISAMPLE);
    wput(w, 0);
}
void intelgpu_3d_emit_sample_mask(intelgpu_3d_writer_t *w, uint32_t mask) {
    wput(w, INTELGPU_3D_CMD_3DSTATE_SAMPLE_MASK);
    wput(w, mask & 0xFFFFu);
}
void intelgpu_3d_emit_depth_buffer(intelgpu_3d_writer_t *w,
                                   const intelgpu_3d_depth_state_t *s) {
    if (!s) { if (w) w->error = true; return; }
    wput(w, INTELGPU_3D_CMD_3DSTATE_DEPTH_BUFFER);
    if (s->enable) {
        uint32_t pitch = s->pitch ? s->pitch - 1u : 0u;
        uint32_t qpitch = ((s->height + 3u) & ~3u) >> 2;
        wput(w, (pitch & 0x3FFFFu) |
                (INTELGPU_3D_CMD_DEPTH_FMT_D32_FLOAT << 18) |
                (1u << 28) | (INTELGPU_3D_CMD_SURFTYPE_2D << 29));
        wput(w, s->va);
        wput(w, 0);
        wput(w, (((s->height ? s->height - 1u : 0u) & 0x3FFFu) << 18) |
                (((s->width ? s->width - 1u : 0u) & 0x3FFFu) << 4));
        wput(w, INTELGPU_3D_MOCS_FIELD(s->mocs_index) & 0x7Fu);
        wput(w, 0);
        wput(w, qpitch & 0x7FFFu);
    } else {
        wput(w, (INTELGPU_3D_CMD_SURFTYPE_NULL << 29) |
                (INTELGPU_3D_CMD_DEPTH_FMT_D32_FLOAT << 18));
        wput(w, 0); wput(w, 0); wput(w, 0); wput(w, 0); wput(w, 0); wput(w, 0);
    }
}
void intelgpu_3d_emit_stencil_buffer(intelgpu_3d_writer_t *w) {
    wput(w, INTELGPU_3D_CMD_3DSTATE_STENCIL_BUFFER);
    wput(w, 0); wput(w, 0); wput(w, 0); wput(w, 0);
}
void intelgpu_3d_emit_wm_depth_stencil(intelgpu_3d_writer_t *w, bool depth_test,
                                       bool depth_write, uint32_t compare) {
    wput(w, INTELGPU_3D_CMD_3DSTATE_WM_DEPTH_STENCIL);
    wput(w, (depth_write ? 1u : 0u) | (depth_test ? 2u : 0u) | ((compare & 7u) << 5));
    wput(w, 0);
    wput(w, 0);
}
void intelgpu_3d_emit_drawing_rectangle(intelgpu_3d_writer_t *w,
                                        uint32_t xmin, uint32_t ymin,
                                        uint32_t xmax, uint32_t ymax) {
    wput(w, INTELGPU_3D_CMD_3DSTATE_DRAWING_RECTANGLE);
    wput(w, (xmin & 0xFFFFu) | ((ymin & 0xFFFFu) << 16));
    wput(w, (xmax & 0xFFFFu) | ((ymax & 0xFFFFu) << 16));
    wput(w, 0); /* origin 0,0 */
}
void intelgpu_3d_emit_viewport_ptr_sf_clip(intelgpu_3d_writer_t *w, uint32_t offset) {
    wput(w, INTELGPU_3D_CMD_3DSTATE_VIEWPORT_PTR_SF_CLIP);
    wput(w, offset & 0xFFFFFFC0u);
}
void intelgpu_3d_emit_viewport_ptr_cc(intelgpu_3d_writer_t *w, uint32_t offset) {
    wput(w, INTELGPU_3D_CMD_3DSTATE_VIEWPORT_PTR_CC);
    wput(w, offset & 0xFFFFFFE0u);
}
void intelgpu_3d_emit_scissor_ptr(intelgpu_3d_writer_t *w, uint32_t offset) {
    wput(w, INTELGPU_3D_CMD_3DSTATE_SCISSOR_PTR);
    wput(w, offset & 0xFFFFFFE0u);
}
void intelgpu_3d_emit_cc_state_ptr(intelgpu_3d_writer_t *w, uint32_t offset) {
    wput(w, INTELGPU_3D_CMD_3DSTATE_CC_STATE_PTR);
    wput(w, 1u | (offset & 0xFFFFFFC0u));
}
void intelgpu_3d_emit_blend_state_ptr(intelgpu_3d_writer_t *w, uint32_t offset) {
    wput(w, INTELGPU_3D_CMD_3DSTATE_BLEND_STATE_PTR);
    wput(w, 1u | (offset & 0xFFFFFFC0u));
}
void intelgpu_3d_emit_sampler_ptr_ps(intelgpu_3d_writer_t *w, uint32_t offset) {
    wput(w, INTELGPU_3D_CMD_3DSTATE_SAMPLER_PTR_PS);
    wput(w, offset & 0xFFFFFFE0u);
}
void intelgpu_3d_emit_binding_table_ptr_ps(intelgpu_3d_writer_t *w, uint32_t offset) {
    wput(w, INTELGPU_3D_CMD_3DSTATE_BT_PTR_PS);
    wput(w, offset & 0x0000FFE0u);
}
void intelgpu_3d_emit_binding_table_ptr_vs(intelgpu_3d_writer_t *w, uint32_t offset) {
    wput(w, INTELGPU_3D_CMD_3DSTATE_BT_PTR_VS);
    wput(w, offset & 0x0000FFE0u);
}
static void emit_constant(intelgpu_3d_writer_t *w, uint32_t header,
                          const uint32_t lengths[4], const uint32_t addrs[4]) {
    wput(w, header);
    uint32_t l0 = lengths ? lengths[0] : 0u, l1 = lengths ? lengths[1] : 0u;
    uint32_t l2 = lengths ? lengths[2] : 0u, l3 = lengths ? lengths[3] : 0u;
    wput(w, (l0 & 0xFFFFu) | ((l1 & 0xFFFFu) << 16));
    wput(w, (l2 & 0xFFFFu) | ((l3 & 0xFFFFu) << 16));
    for (uint32_t i = 0; i < 4; i++) {
        wput(w, addrs ? (addrs[i] & 0xFFFFFFE0u) : 0u);
        wput(w, 0);
    }
}
void intelgpu_3d_emit_constant_vs(intelgpu_3d_writer_t *w, const uint32_t lengths[4],
                                  const uint32_t addrs[4]) {
    emit_constant(w, INTELGPU_3D_CMD_3DSTATE_CONSTANT_VS, lengths, addrs);
}
void intelgpu_3d_emit_constant_ps(intelgpu_3d_writer_t *w, const uint32_t lengths[4],
                                  const uint32_t addrs[4]) {
    emit_constant(w, INTELGPU_3D_CMD_3DSTATE_CONSTANT_PS, lengths, addrs);
}
void intelgpu_3d_emit_primitive(intelgpu_3d_writer_t *w, uint32_t topology,
                                uint32_t vertex_count, uint32_t instance_count) {
    wput(w, INTELGPU_3D_CMD_3DPRIMITIVE);
    wput(w, (topology & 0x3Fu) | (1u << 8)); /* indexed draw = random vertex access */
    wput(w, vertex_count);
    wput(w, 0); /* StartVertexLocation */
    wput(w, instance_count);
    wput(w, 0); /* StartInstanceLocation */
    wput(w, 0); /* BaseVertexLocation */
}

/* ---------------- resolved blend values ---------------- */
typedef struct {
    bool blend, independent;
    uint32_t src, dst, src_a, dst_a, color_op, alpha_op;
} blend_vals_t;

static bool resolve_blend(const intelgpu_3d_state_desc_t *desc, blend_vals_t *b) {
    if (!desc || !b) return false;
    memset(b, 0, sizeof *b);
    b->blend = desc->blend;
    if (!desc->blend) {
        b->src = INTELGPU_3D_BLENDFACTOR_ONE;
        b->dst = INTELGPU_3D_BLENDFACTOR_ZERO;
        b->src_a = INTELGPU_3D_BLENDFACTOR_ONE;
        b->dst_a = INTELGPU_3D_BLENDFACTOR_ZERO;
        b->color_op = INTELGPU_3D_BLENDOP_ADD;
        b->alpha_op = INTELGPU_3D_BLENDOP_ADD;
        return true;
    }
    if (!intelgpu_3d_map_blend_factor(desc->src_blend, &b->src) ||
        !intelgpu_3d_map_blend_factor(desc->dst_blend, &b->dst) ||
        !intelgpu_3d_map_blend_factor(desc->src_alpha, &b->src_a) ||
        !intelgpu_3d_map_blend_factor(desc->dst_alpha, &b->dst_a) ||
        !intelgpu_3d_map_blend_op(desc->blend_op, &b->color_op) ||
        !intelgpu_3d_map_blend_op(desc->alpha_op, &b->alpha_op))
        return false;
    b->independent = (b->src != b->src_a || b->dst != b->dst_a || b->color_op != b->alpha_op);
    return true;
}

/* ---------------- state buffer fill ---------------- */
bool intelgpu_3d_fill_state_memory(const intelgpu_3d_state_desc_t *desc,
                                   const intelgpu_3d_gpu_layout_t *gpu,
                                   void *state_mem, uint32_t state_bytes) {
    if (!desc || !gpu || !state_mem || state_bytes < INTELGPU_3D_STATE_TOTAL_BYTES) return false;
    if (!desc->width || !desc->height || desc->width > INTELGPU_3D_MAX_DIM ||
        desc->height > INTELGPU_3D_MAX_DIM) return false;
    if (desc->color_pitch < desc->width * 4u || (desc->color_pitch & 63u) ||
        desc->color_pitch > 0x40000u) return false;
    if (!desc->vw || !desc->vh || desc->vx > desc->width || desc->vy > desc->height ||
        desc->vw > desc->width - desc->vx || desc->vh > desc->height - desc->vy) return false;
    if (!(desc->minz >= 0.0f && desc->maxz <= 1.0f && desc->minz <= desc->maxz)) return false;
    if (desc->ntextures > GPU3D_MAX_TEXTURES) return false;
    for (uint32_t i = 0; i < desc->ntextures; i++) {
        const intelgpu_3d_texture_desc_t *td = &desc->texture[i];
        if (!td->width || !td->height || td->width > 2048u || td->height > 2048u ||
            td->pitch < td->width * 4u || td->pitch > 0x40000u) return false;
        if (td->format != INTELGPU_3D_FMT_R8G8B8A8_UNORM &&
            td->format != INTELGPU_3D_FMT_B8G8R8A8_UNORM) return false;
        if (!gpu->texture_va[i] || (gpu->texture_va[i] & 63u)) return false;
        if (td->address_u < 1u || td->address_u > 5u ||
            td->address_v < 1u || td->address_v > 5u) return false;
    }
    blend_vals_t bv;
    if (!resolve_blend(desc, &bv)) return false;

    uint8_t *base = (uint8_t *)state_mem;
    memset(base, 0, INTELGPU_3D_STATE_TOTAL_BYTES);

    intelgpu_3d_render_surface_state_t ss;
    intelgpu_3d_build_render_surface_state(&ss, gpu->color_va, desc->width, desc->height,
                                           desc->color_pitch,
                                           desc->bgra ? INTELGPU_3D_FMT_B8G8R8A8_UNORM
                                                      : INTELGPU_3D_FMT_R8G8B8A8_UNORM,
                                           INTELGPU_3D_MOCS_WB_INDEX);
    memcpy(base + INTELGPU_3D_RT_SURFACE_OFFSET, &ss, sizeof ss);

    uint32_t *psbt = (uint32_t *)(void *)(base + INTELGPU_3D_PS_BINDING_TABLE_OFFSET);
    psbt[0] = INTELGPU_3D_RT_SURFACE_OFFSET;
    for (uint32_t i = 0; i < desc->ntextures; i++)
        psbt[1u + i] = INTELGPU_3D_TEX_SURFACE_OFFSET + i * 64u;
    /* VS binding table slot remains zeroed (no VS resources). */

    for (uint32_t i = 0; i < GPU3D_MAX_TEXTURES; i++) {
        intelgpu_3d_sampler_state_t sampler;
        if (i < desc->ntextures) {
            const intelgpu_3d_texture_desc_t *td = &desc->texture[i];
            bool needs_border = (td->address_u == 4u || td->address_v == 4u);
            uint32_t border_offset = needs_border
                ? (INTELGPU_3D_BORDER_COLOR_OFFSET + i * 64u) : 0u;
            intelgpu_3d_build_sampler_state_border(&sampler, td->linear,
                                                   td->address_u, td->address_v,
                                                   border_offset);
        } else {
            intelgpu_3d_build_sampler_state_disabled(&sampler);
        }
        memcpy(base + INTELGPU_3D_SAMPLER_OFFSET + i * 16u, &sampler, sizeof sampler);
    }

    for (uint32_t i = 0; i < desc->ntextures; i++) {
        intelgpu_3d_render_surface_state_t ts;
        intelgpu_3d_build_texture_surface_state(&ts, gpu->texture_va[i],
                                                desc->texture[i].width, desc->texture[i].height,
                                                desc->texture[i].pitch, desc->texture[i].format,
                                                INTELGPU_3D_MOCS_WB_INDEX);
        memcpy(base + INTELGPU_3D_TEX_SURFACE_OFFSET + i * 64u, &ts, sizeof ts);
        intelgpu_3d_border_color_state_t bc;
        intelgpu_3d_build_border_color_state(&bc, desc->texture[i].border);
        memcpy(base + INTELGPU_3D_BORDER_COLOR_OFFSET + i * 64u, &bc, sizeof bc);
    }

    intelgpu_3d_blend_state_t blend;
    intelgpu_3d_build_blend_state(&blend, bv.blend, bv.src, bv.dst, bv.color_op,
                                  bv.src_a, bv.dst_a, bv.alpha_op, bv.independent,
                                  desc->color_mask);
    memcpy(base + INTELGPU_3D_BLEND_OFFSET, &blend, sizeof blend);

    intelgpu_3d_color_calc_state_t cc;
    intelgpu_3d_build_color_calc_state(&cc);
    memcpy(base + INTELGPU_3D_CC_OFFSET, &cc, sizeof cc);

    intelgpu_3d_sf_clip_viewport_t vp;
    intelgpu_3d_build_sf_clip_viewport(&vp, desc->vx, desc->vy, desc->vw, desc->vh,
                                       desc->minz, desc->maxz);
    memcpy(base + INTELGPU_3D_SF_VIEWPORT_OFFSET, &vp, sizeof vp);

    intelgpu_3d_scissor_rect_t sc;
    intelgpu_3d_build_scissor_rect(&sc, desc->vx, desc->vy,
                                   desc->vx + desc->vw - 1u, desc->vy + desc->vh - 1u);
    memcpy(base + INTELGPU_3D_SCISSOR_OFFSET, &sc, sizeof sc);

    intelgpu_3d_cc_viewport_t ccvp;
    intelgpu_3d_build_cc_viewport(&ccvp, desc->minz, desc->maxz);
    memcpy(base + INTELGPU_3D_CC_VIEWPORT_OFFSET, &ccvp, sizeof ccvp);
    return true;
}

/* ---------------- full draw batch ---------------- */
bool intelgpu_3d_build_draw_batch(const intelgpu_3d_state_desc_t *desc,
                                  const intelgpu_3d_gpu_layout_t *gpu,
                                  uint32_t *batch, uint32_t batch_cap_words,
                                  uint32_t *out_nwords, char *why, size_t why_cap) {
    if (why && why_cap) why[0] = 0;
    if (out_nwords) *out_nwords = 0;
    if (!desc || !gpu || !batch || !batch_cap_words || !out_nwords)
        return set_why(why, why_cap, "invalid batch arguments");
    if (!desc->width || !desc->height || desc->width > INTELGPU_3D_MAX_DIM ||
        desc->height > INTELGPU_3D_MAX_DIM)
        return set_why(why, why_cap, "dimensions out of range");
    if (desc->color_pitch < desc->width * 4u || (desc->color_pitch & 63u) ||
        desc->color_pitch > 0x40000u)
        return set_why(why, why_cap, "color pitch invalid");
    if (desc->has_depth && (desc->depth_pitch < desc->width * 4u || (desc->depth_pitch & 63u) ||
                            desc->depth_pitch > 0x40000u))
        return set_why(why, why_cap, "depth pitch invalid");
    if (!desc->vw || !desc->vh || desc->vx > desc->width || desc->vy > desc->height ||
        desc->vw > desc->width - desc->vx || desc->vh > desc->height - desc->vy)
        return set_why(why, why_cap, "viewport out of range");
    if (!(desc->minz >= 0.0f && desc->maxz <= 1.0f && desc->minz <= desc->maxz))
        return set_why(why, why_cap, "invalid depth range");
    if (!desc->input_slots || desc->input_slots > INTELGPU_3D_MAX_INPUT_SLOTS)
        return set_why(why, why_cap, "input_slots out of range");
    if (!desc->nvertices || desc->nvertices > INTELGPU_3D_MAX_VERTICES ||
        desc->nindices < 3u || desc->nindices > INTELGPU_3D_MAX_INDICES)
        return set_why(why, why_cap, "vertex/index count out of range");
    if (desc->cull < 1u || desc->cull > 3u) return set_why(why, why_cap, "invalid cull mode");
    if (desc->color_mask > 15u) return set_why(why, why_cap, "invalid color mask");
    blend_vals_t bv;
    if (!resolve_blend(desc, &bv)) return set_why(why, why_cap, "invalid blend state");
    uint32_t gen9_cmp = INTELGPU_3D_CMP_ALWAYS;
    if (desc->depth_test) {
        if (!intelgpu_3d_map_compare(desc->depth_func, &gen9_cmp))
            return set_why(why, why_cap, "invalid depth compare");
    }

    const intelgpu_3d_program_t *prog = &desc->prog;
    if ((prog->vs_kernel_offset & 63u) || (prog->ps_kernel_offset & 63u) ||
        prog->vs_kernel_offset > 0x3FFFFFC0u || prog->ps_kernel_offset > 0x3FFFFFC0u)
        return set_why(why, why_cap, "shader kernel offset misaligned");
    if (prog->vs_bytes > prog->vs_padded_bytes || prog->ps_bytes > prog->ps_padded_bytes)
        return set_why(why, why_cap, "shader padding metadata invalid");
    if (prog->ps_kernel_offset + prog->ps_padded_bytes > 0xFFFFFFC0u)
        return set_why(why, why_cap, "shader buffer size overflow");
    if (prog->ps_varying_count > INTELGPU_3D_MAX_SEMANTICS ||
        prog->vs_varying_count > INTELGPU_3D_MAX_SEMANTICS ||
        prog->ps_varying_count > 32u || prog->vs_varying_count > 32u)
        return set_why(why, why_cap, "varying count out of range");
    if (prog->vs_input_slots > desc->input_slots)
        return set_why(why, why_cap, "shader input slots exceed draw input_slots");
    for (uint32_t i = 0; i < prog->ps_varying_count; i++)
        if (prog->ps_semantic_vs_slot[i] >= prog->vs_varying_count)
            return set_why(why, why_cap, "pixel varying mapping invalid");
    if (prog->ps_varying_count && prog->ps_sbe_max_source >= prog->vs_varying_count)
        return set_why(why, why_cap, "pixel SBE source invalid");
    if (desc->ntextures > GPU3D_MAX_TEXTURES)
        return set_why(why, why_cap, "too many textures");
    for (uint32_t i = 0; i < desc->ntextures; i++) {
        const intelgpu_3d_texture_desc_t *td = &desc->texture[i];
        if (!td->width || !td->height || td->width > 2048u || td->height > 2048u ||
            td->pitch < td->width * 4u || td->pitch > 0x40000u)
            return set_why(why, why_cap, "texture dimensions/pitch invalid");
        if (td->format != INTELGPU_3D_FMT_R8G8B8A8_UNORM &&
            td->format != INTELGPU_3D_FMT_B8G8R8A8_UNORM)
            return set_why(why, why_cap, "unsupported texture format");
        if (td->address_u < 1u || td->address_u > 5u ||
            td->address_v < 1u || td->address_v > 5u)
            return set_why(why, why_cap, "unsupported texture addressing");
        if (!gpu->texture_va[i] || (gpu->texture_va[i] & 0x3Fu))
            return set_why(why, why_cap, "invalid texture GPU address");
    }
    if (prog->ps_sampler_max > desc->ntextures)
        return set_why(why, why_cap, "pixel shader sampler exceeds draw textures");

    if (!gpu->color_va || (gpu->color_va & 0x3Fu) ||
        !gpu->vbo_va || (gpu->vbo_va & 0x3Fu) ||
        !gpu->ibo_va || (gpu->ibo_va & 0x3Fu) ||
        !gpu->state_va || (gpu->state_va & 0xFFFu) ||
        !gpu->instr_va || (gpu->instr_va & 0xFFFu))
        return set_why(why, why_cap, "invalid GPU address/alignment");
    if (desc->has_depth && (!gpu->depth_va || (gpu->depth_va & 0x3Fu)))
        return set_why(why, why_cap, "invalid depth GPU address");
    if (!gpu->state_pages || gpu->state_pages > 0xFFFFFu ||
        !gpu->instr_pages || gpu->instr_pages > 0xFFFFFu)
        return set_why(why, why_cap, "invalid base buffer size");
    uint64_t instr_bytes = (uint64_t)gpu->instr_pages * 4096u;
    if ((uint64_t)prog->ps_kernel_offset + prog->ps_padded_bytes > instr_bytes)
        return set_why(why, why_cap, "instruction buffer too small for kernels");

    intelgpu_3d_writer_t wr;
    intelgpu_3d_writer_init(&wr, batch, batch_cap_words);

    /* 1. cache invalidate, select 3D pipeline, pre-SBA render target flush */
    intelgpu_3d_emit_pipe_control(&wr, INTELGPU_3D_PIPE_FLUSH_INVALIDATE, 0, 0, 0, 0);
    intelgpu_3d_emit_pipeline_select(&wr);
    intelgpu_3d_emit_pipe_control(&wr,
        INTELGPU_3D_PIPE_DC_FLUSH | INTELGPU_3D_PIPE_RT_FLUSH | INTELGPU_3D_PIPE_CS_STALL,
        0, 0, 0, 0);

    /* 2. state base addresses: state buffer for surface/dynamic/general/indirect,
     *    shader code buffer for instructions. */
    intelgpu_3d_state_base_t sba;
    sba.general_va = gpu->state_va;
    sba.surface_va = gpu->state_va;
    sba.dynamic_va = gpu->state_va;
    sba.indirect_va = gpu->state_va;
    sba.instruction_va = gpu->instr_va;
    sba.general_pages = gpu->state_pages;
    sba.dynamic_pages = gpu->state_pages;
    sba.indirect_pages = gpu->state_pages;
    sba.instruction_pages = gpu->instr_pages;
    sba.mocs_index = INTELGPU_3D_MOCS_WB_INDEX;
    intelgpu_3d_emit_state_base_address(&wr, &sba);

    /* 3. URB allocation: VS VUE holds max(input slots, header+position+varyings) */
    uint32_t out_slots = 2u + prog->vs_varying_count;
    uint32_t need_slots = desc->input_slots > out_slots ? desc->input_slots : out_slots;
    uint32_t chunks = (need_slots + 3u) / 4u;
    if (!chunks) chunks = 1u;
    intelgpu_3d_emit_urb_vs(&wr, 64u, chunks, 0u);
    intelgpu_3d_emit_urb_hs(&wr, 0, 0, 0);
    intelgpu_3d_emit_urb_ds(&wr, 0, 0, 0);
    intelgpu_3d_emit_urb_gs(&wr, 0, 0, 0);

    /* 4. vertex fetch: single interleaved VBO, one R32G32B32A32 element per slot */
    intelgpu_3d_emit_vf(&wr);
    intelgpu_3d_emit_vf_topology(&wr, desc->strip ? INTELGPU_3D_CMD_3DPRIM_TRISTRIP
                                                  : INTELGPU_3D_CMD_3DPRIM_TRILIST);
    for (uint32_t i = 0; i < desc->input_slots; i++)
        intelgpu_3d_emit_vf_instancing(&wr, i, false, 0);
    intelgpu_3d_emit_vf_sgvs(&wr);

    intelgpu_3d_vertex_buffer_t vb;
    vb.va = gpu->vbo_va;
    vb.size = desc->input_slots * 16u * desc->nvertices;
    vb.pitch = desc->input_slots * 16u;
    vb.index = 0u;
    vb.mocs_index = INTELGPU_3D_MOCS_WB_INDEX;
    intelgpu_3d_emit_vertex_buffers(&wr, &vb, 1);

    intelgpu_3d_vertex_element_t els[INTELGPU_3D_MAX_INPUT_SLOTS];
    memset(els, 0, sizeof els);
    for (uint32_t i = 0; i < desc->input_slots; i++) {
        els[i].format = INTELGPU_3D_FMT_R32G32B32A32_FLOAT;
        els[i].source_offset = i * 16u;
        els[i].buffer_index = 0u;
        for (uint32_t c = 0; c < 4; c++) els[i].comp[c] = INTELGPU_3D_VFCOMP_STORE_SRC;
    }
    intelgpu_3d_emit_vertex_elements(&wr, els, desc->input_slots);

    intelgpu_3d_emit_index_buffer(&wr, gpu->ibo_va, desc->nindices * 2u,
                                  INTELGPU_3D_CMD_INDEX_WORD, INTELGPU_3D_MOCS_WB_INDEX);

    /* 5. shader stages */
    intelgpu_3d_vs_state_t vs;
    memset(&vs, 0, sizeof vs);
    vs.kernel_offset = prog->vs_kernel_offset;
    vs.urb_read_offset = 0u;
    vs.urb_read_length = (desc->input_slots + 1u) / 2u;
    if (!vs.urb_read_length) vs.urb_read_length = 1u;
    vs.urb_grf_start = 2u;
    vs.urb_output_offset = 1u;
    vs.urb_output_length = prog->vs_varying_count ? (prog->vs_varying_count + 1u) / 2u : 0u;
    vs.max_threads = 31u;
    vs.binding_table_count = 0u;
    vs.sampler_count = 0u;
    vs.enable = true;
    vs.simd8 = true;
    intelgpu_3d_emit_vs(&wr, &vs);

    intelgpu_3d_ps_state_t ps;
    memset(&ps, 0, sizeof ps);
    ps.kernel_offset = prog->ps_kernel_offset;
    ps.setup_grf_start = 4u;
    ps.max_threads = 63u;
    ps.binding_table_count = 1u + desc->ntextures;
    ps.sampler_count = desc->ntextures;
    ps.num_varyings = prog->ps_varying_count;
    ps.valid = true;
    intelgpu_3d_emit_ps(&wr, &ps);
    intelgpu_3d_emit_ps_extra(&wr, prog->ps_varying_count != 0u);
    intelgpu_3d_emit_ps_blend(&wr, bv.blend, bv.src, bv.dst, bv.src_a, bv.dst_a,
                              bv.independent);
    intelgpu_3d_emit_wm(&wr, 1u); /* BIM_PERSPECTIVE_PIXEL */
    intelgpu_3d_emit_sf(&wr);
    intelgpu_3d_emit_clip(&wr, true);

    uint32_t sbe_rlen = prog->ps_varying_count ? (prog->ps_sbe_max_source + 2u) / 2u : 0u;
    intelgpu_3d_emit_sbe(&wr, prog->ps_varying_count, 1u, sbe_rlen);
    uint8_t swiz_src[INTELGPU_3D_MAX_SEMANTICS];
    memset(swiz_src, 0, sizeof swiz_src);
    for (uint32_t i = 0; i < prog->ps_varying_count && i < INTELGPU_3D_MAX_SEMANTICS; i++)
        swiz_src[i] = prog->ps_semantic_vs_slot[i];
    intelgpu_3d_emit_sbe_swiz(&wr, swiz_src, prog->ps_varying_count);

    intelgpu_3d_emit_raster(&wr, desc->cull, desc->front_ccw);
    intelgpu_3d_emit_multisample(&wr);
    intelgpu_3d_emit_sample_mask(&wr, 1u);

    /* 6. depth/stencil: null depth uses SURFTYPE_NULL + disabled test/write */
    intelgpu_3d_depth_state_t ds;
    memset(&ds, 0, sizeof ds);
    ds.enable = desc->has_depth;
    ds.va = desc->has_depth ? gpu->depth_va : 0u;
    ds.width = desc->width;
    ds.height = desc->height;
    ds.pitch = desc->depth_pitch;
    ds.mocs_index = INTELGPU_3D_MOCS_WB_INDEX;
    intelgpu_3d_emit_depth_buffer(&wr, &ds);
    intelgpu_3d_emit_stencil_buffer(&wr);
    bool dtest = desc->has_depth && desc->depth_test;
    bool dwrite = desc->has_depth && desc->depth_write;
    intelgpu_3d_emit_wm_depth_stencil(&wr, dtest, dwrite,
                                      dtest ? gen9_cmp : INTELGPU_3D_CMP_ALWAYS);

    intelgpu_3d_emit_drawing_rectangle(&wr, 0u, 0u, desc->width - 1u, desc->height - 1u);

    /* 7. pointer packets (all relative to dynamic/surface state base) */
    intelgpu_3d_emit_viewport_ptr_sf_clip(&wr, INTELGPU_3D_SF_VIEWPORT_OFFSET);
    intelgpu_3d_emit_viewport_ptr_cc(&wr, INTELGPU_3D_CC_VIEWPORT_OFFSET);
    intelgpu_3d_emit_scissor_ptr(&wr, INTELGPU_3D_SCISSOR_OFFSET);
    intelgpu_3d_emit_cc_state_ptr(&wr, INTELGPU_3D_CC_OFFSET);
    intelgpu_3d_emit_blend_state_ptr(&wr, INTELGPU_3D_BLEND_OFFSET);
    intelgpu_3d_emit_sampler_ptr_ps(&wr, INTELGPU_3D_SAMPLER_OFFSET);
    intelgpu_3d_emit_binding_table_ptr_ps(&wr, INTELGPU_3D_PS_BINDING_TABLE_OFFSET);
    intelgpu_3d_emit_binding_table_ptr_vs(&wr, INTELGPU_3D_VS_BINDING_TABLE_OFFSET);

    /* 8. no constant buffers: SM3 DEF/constant rows are compiled to immediates */
    static const uint32_t zero_lengths[4] = { 0, 0, 0, 0 };
    static const uint32_t zero_addrs[4] = { 0, 0, 0, 0 };
    intelgpu_3d_emit_constant_vs(&wr, zero_lengths, zero_addrs);
    intelgpu_3d_emit_constant_ps(&wr, zero_lengths, zero_addrs);

    /* 9. draw */
    intelgpu_3d_emit_primitive(&wr, desc->strip ? INTELGPU_3D_CMD_3DPRIM_TRISTRIP
                                                : INTELGPU_3D_CMD_3DPRIM_TRILIST,
                               desc->nindices, 1u);

    /* 10. flush render/depth writes before the appended completion fence */
    intelgpu_3d_emit_pipe_control(&wr, INTELGPU_3D_PIPE_FLUSH_DRAW_END, 0, 0, 0, 0);

    if (!intelgpu_3d_writer_ok(&wr)) return set_why(why, why_cap, "batch buffer capacity exceeded");
    *out_nwords = wr.n;
    return true;
}

/* ============================================================
 * gpu3d_backend_t front end
 * ============================================================ */
enum { ST_ABSENT = 0, ST_READY = 1, ST_FAULTED = 2 };
static int B_state = ST_ABSENT;
static uint32_t B_completed;
static uint32_t B_failed_submits;
static uint32_t B_pinned_objects;
static uint32_t B_cache_hits, B_cache_grows;
static bool B_selftest_attempted, B_selftest_passed, B_selftest_active;
static char B_status[192] = "Intel 3D: not initialized";
static char B_selftest_status[192] = "Intel 3D self-test: not run";

static void set_status(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(B_status, sizeof B_status, fmt, ap);
    va_end(ap);
}
static void set_selftest_status(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(B_selftest_status, sizeof B_selftest_status, fmt, ap);
    va_end(ap);
}
bool intelgpu_3d_available_internal(void) {
    return B_state == ST_READY && intelgpu_cmd_ready() && !intelgpu_cmd_wedged();
}
const char *intelgpu_3d_status_internal(void) {
    return B_status;
}
const char *intelgpu_3d_selftest_status_internal(void) {
    return B_selftest_status;
}
bool intelgpu_3d_selftest_passed_internal(void) {
    return B_selftest_passed;
}

/* Resident staging objects.  A successful draw leaves its colour, depth,
 * vertex/index, shader, state and batch buffers mapped in the GGTT and the
 * next draw reuses them whenever their capacity is large enough.  This avoids
 * per-draw page-table updates and low-memory allocations, while a failed
 * submit invalidates (pins) the whole set exactly as before so a timed-out
 * GPU never sees freed pages. */
typedef struct {
    intelgpu_gtt_obj_t obj;
    bool live;
} intelgpu_3d_cache_slot_t;
typedef struct {
    intelgpu_3d_cache_slot_t color, depth, vbo, ibo, shader, state, batch;
    intelgpu_3d_cache_slot_t tex[GPU3D_MAX_TEXTURES];
} intelgpu_3d_cache_t;
static intelgpu_3d_cache_t B_cache;

static void cache_slot_release(intelgpu_3d_cache_slot_t *s) {
    if (s && s->live) intelgpu_gtt_free(&s->obj);
    if (s) memset(s, 0, sizeof *s);
}
void intelgpu_3d_cache_release_internal(void) {
    cache_slot_release(&B_cache.color);
    cache_slot_release(&B_cache.depth);
    cache_slot_release(&B_cache.vbo);
    cache_slot_release(&B_cache.ibo);
    cache_slot_release(&B_cache.shader);
    cache_slot_release(&B_cache.state);
    cache_slot_release(&B_cache.batch);
    for (uint32_t i = 0; i < GPU3D_MAX_TEXTURES; i++) cache_slot_release(&B_cache.tex[i]);
    B_cache_hits = B_cache_grows = 0;
}
static uint32_t cache_live_count(void) {
    const intelgpu_3d_cache_slot_t *slots[] = {
        &B_cache.color, &B_cache.depth, &B_cache.vbo, &B_cache.ibo,
        &B_cache.shader, &B_cache.state, &B_cache.batch
    };
    uint32_t n = 0;
    for (size_t i = 0; i < ARRAY_LEN(slots); i++) if (slots[i]->live) n++;
    for (uint32_t i = 0; i < GPU3D_MAX_TEXTURES; i++) if (B_cache.tex[i].live) n++;
    return n;
}
static bool cache_ensure(intelgpu_3d_cache_slot_t *s, uint32_t bytes, uint32_t align) {
    if (s->live && s->obj.bytes >= bytes) { B_cache_hits++; return true; }
    intelgpu_gtt_obj_t n;
    memset(&n, 0, sizeof n);
    if (!intelgpu_gtt_alloc(&n, bytes, align)) return false;
    if (s->live) intelgpu_gtt_free(&s->obj);
    s->obj = n;
    s->live = true;
    B_cache_grows++;
    return true;
}
/* Called after an unconfirmed submit: the GPU may still read every resident
 * page, so leave them mapped and start a fresh cache on the next init. */
static uint32_t cache_pin_all(void) {
    uint32_t n = cache_live_count();
    B_pinned_objects += n;
    memset(&B_cache, 0, sizeof B_cache);
    return n;
}
void intelgpu_3d_diagnostics_internal(char *out, size_t cap) {
    if (!out || !cap) return;
    snprintf(out, cap,
             "Intel 3D: state=%s completed=%u failed_submits=%u pinned_objects=%u cache_live=%u cache_hits=%u cache_grows=%u selftest=%s status=%s\n",
             B_state == ST_READY ? "ready" : (B_state == ST_FAULTED ? "faulted" : "absent"),
             B_completed, B_failed_submits, B_pinned_objects,
             cache_live_count(), B_cache_hits, B_cache_grows,
             B_selftest_attempted ? (B_selftest_passed ? "passed" : "failed") : "not-run",
             B_status);
}

static bool intel_init(void) {
    if (!intelgpu_cmd_ready()) {
        set_status("Intel 3D unavailable: RCS submission not ready (boot with intelgpu=submit or all)");
        if (B_state == ST_READY) B_state = ST_ABSENT;
        return false;
    }
    if (intelgpu_cmd_wedged()) {
        set_status("Intel 3D unavailable: RCS wedged; CPU fallback retained");
        if (B_state == ST_READY) B_state = ST_ABSENT;
        return false;
    }
    if (intelgpu_is_lp()) {
        set_status("Intel 3D unavailable: Gen9 LP 3D pipeline not enabled (big-core Gen9 only)");
        B_state = ST_ABSENT;
        return false;
    }
    if (B_state == ST_READY && B_selftest_passed) return true;
    if (B_selftest_passed) {
        /* Re-init after a failed user submit clears the fault without
         * repeating the deterministic self-test. */
        B_state = ST_READY;
        set_status("Intel Gen9 3D ready: self-test passed (VS/PS subset + 2D textures)");
        return true;
    }
    bool ok = intelgpu_3d_selftest_internal();
    klog("intelgpu: %s", B_selftest_status);
    if (!ok) {
        if (B_state != ST_FAULTED) B_state = ST_ABSENT;
        set_status("Intel Gen9 3D unavailable: %s; CPU fallback retained", B_selftest_status);
        return false;
    }
    B_state = ST_READY;
    set_status("Intel Gen9 3D ready: self-test passed (VS/PS subset + 2D textures; MOCS index 2 WB)");
    return true;
}
static bool intel_available(void) {
    return intelgpu_3d_available_internal();
}
static bool intel_float_depth(void) {
    return intelgpu_3d_available_internal();
}
static uint32_t intel_completed(void) {
    return B_completed;
}

static bool compile_draw_alloc(const gpu3d_draw_t *d, intelgpu_3d_program_t *prog,
                               uint32_t **vs_words, uint32_t **ps_words,
                               char *why, size_t why_cap) {
    uint32_t cap = 512u;
    for (;;) {
        uint32_t *vw = (uint32_t *)kmalloc((size_t)cap * 4u);
        uint32_t *pw = (uint32_t *)kmalloc((size_t)cap * 4u);
        if (!vw || !pw) {
            if (vw) kfree(vw);
            if (pw) kfree(pw);
            if (why && why_cap) snprintf(why, why_cap, "out of host memory for shader compile");
            return false;
        }
        char local_why[128];
        local_why[0] = 0;
        if (intelgpu_3d_compile_program(d, vw, cap, pw, cap, prog, local_why, sizeof local_why)) {
            *vs_words = vw;
            *ps_words = pw;
            if (why && why_cap) why[0] = 0;
            return true;
        }
        kfree(vw);
        kfree(pw);
        if (contains(local_why, "capacity") && cap < INTELGPU_3D_MAX_STAGE_WORDS) {
            cap <<= 1;
            if (cap > INTELGPU_3D_MAX_STAGE_WORDS) cap = INTELGPU_3D_MAX_STAGE_WORDS;
            continue;
        }
        if (why && why_cap) snprintf(why, why_cap, "%s", local_why);
        return false;
    }
}

static bool draw_execute(const gpu3d_draw_t *d) {
    char why[128];
    if (!intelgpu_3d_validate_draw(d, why, sizeof why)) {
        set_status("Intel 3D rejected draw: %s", why);
        return false;
    }
    intelgpu_3d_program_t prog;
    memset(&prog, 0, sizeof prog);
    uint32_t *vs_words = NULL, *ps_words = NULL;
    if (!compile_draw_alloc(d, &prog, &vs_words, &ps_words, why, sizeof why)) {
        set_status("Intel 3D rejected shader: %s", why);
        return false;
    }
    intelgpu_3d_state_desc_t desc;
    intelgpu_3d_desc_from_draw(d, &prog, &desc);

    uint64_t color_bytes = (uint64_t)desc.color_pitch * desc.height;
    uint64_t depth_bytes = desc.has_depth ? (uint64_t)desc.depth_pitch * desc.height : 0u;
    uint64_t vbo_bytes = (uint64_t)desc.input_slots * 16u * desc.nvertices;
    uint64_t ibo_bytes = (uint64_t)desc.nindices * 2u;
    uint64_t shader_bytes = prog.shader_buffer_bytes;
    bool ok = color_bytes && color_bytes <= 0x7FFF0000ull &&
              vbo_bytes && vbo_bytes <= 0x7FFF0000ull &&
              ibo_bytes && ibo_bytes <= 0x7FFF0000ull &&
              shader_bytes && shader_bytes <= 0x7FFF0000ull &&
              (!desc.has_depth || (depth_bytes && depth_bytes <= 0x7FFF0000ull));
    if (ok && !cache_ensure(&B_cache.color, (uint32_t)color_bytes, 4096u)) ok = false;
    if (ok && desc.has_depth && !cache_ensure(&B_cache.depth, (uint32_t)depth_bytes, 4096u)) ok = false;
    if (ok && !cache_ensure(&B_cache.vbo, (uint32_t)vbo_bytes, 4096u)) ok = false;
    if (ok && !cache_ensure(&B_cache.ibo, (uint32_t)ibo_bytes, 4096u)) ok = false;
    if (ok && !cache_ensure(&B_cache.shader, (uint32_t)shader_bytes, 4096u)) ok = false;
    if (ok && !cache_ensure(&B_cache.state, INTELGPU_3D_STATE_TOTAL_BYTES, 4096u)) ok = false;
    if (ok && !cache_ensure(&B_cache.batch, INTELGPU_3D_MAX_BATCH_WORDS * 4u, 4096u)) ok = false;
    for (uint32_t i = 0; ok && i < desc.ntextures; i++) {
        uint64_t bytes = (uint64_t)desc.texture[i].pitch * desc.texture[i].height;
        /* One extra cacheline of tail padding for linear sampler overfetch. */
        bytes += 64u;
        if (!bytes || bytes > 0x7FFF0000ull ||
            !cache_ensure(&B_cache.tex[i], (uint32_t)bytes, 4096u)) ok = false;
    }
    if (!ok) {
        kfree(vs_words); kfree(ps_words);
        set_status("Intel 3D staging allocation failed; CPU fallback retained");
        return false;
    }
    intelgpu_gtt_obj_t *color_obj = &B_cache.color.obj;
    intelgpu_gtt_obj_t *depth_obj = desc.has_depth ? &B_cache.depth.obj : NULL;
    intelgpu_gtt_obj_t *vbo_obj = &B_cache.vbo.obj;
    intelgpu_gtt_obj_t *ibo_obj = &B_cache.ibo.obj;
    intelgpu_gtt_obj_t *shader_obj = &B_cache.shader.obj;
    intelgpu_gtt_obj_t *state_obj = &B_cache.state.obj;
    intelgpu_gtt_obj_t *batch_obj = &B_cache.batch.obj;

    if (!intelgpu_3d_pack_shader_code(&prog, vs_words, ps_words, shader_obj->backing,
                                      shader_obj->bytes)) {
        kfree(vs_words); kfree(ps_words);
        set_status("Intel 3D shader pack failed; CPU fallback retained");
        return false;
    }
    kfree(vs_words); kfree(ps_words);
    vs_words = NULL; ps_words = NULL;

    intelgpu_3d_gpu_layout_t layout;
    memset(&layout, 0, sizeof layout);
    layout.color_va = color_obj->ggtt_va;
    layout.depth_va = desc.has_depth ? depth_obj->ggtt_va : 0u;
    layout.vbo_va = vbo_obj->ggtt_va;
    layout.ibo_va = ibo_obj->ggtt_va;
    layout.state_va = state_obj->ggtt_va;
    layout.instr_va = shader_obj->ggtt_va;
    layout.state_pages = state_obj->pages;
    layout.instr_pages = shader_obj->pages;
    for (uint32_t i = 0; i < desc.ntextures; i++) layout.texture_va[i] = B_cache.tex[i].obj.ggtt_va;

    if (!intelgpu_3d_fill_state_memory(&desc, &layout, state_obj->backing, state_obj->bytes)) {
        set_status("Intel 3D state memory build failed");
        return false;
    }

    for (uint32_t y = 0; y < desc.height; y++) {
        memcpy((uint8_t *)color_obj->backing + (size_t)y * desc.color_pitch,
               d->color + (size_t)y * d->color_pitch, (size_t)d->width * 4u);
        if (desc.has_depth) {
            memcpy((uint8_t *)depth_obj->backing + (size_t)y * desc.depth_pitch,
                   (const uint8_t *)d->depth + (size_t)y * d->depth_pitch,
                   (size_t)d->width * 4u);
        }
    }
    memcpy(vbo_obj->backing, d->vertices, (size_t)vbo_bytes);
    memcpy(ibo_obj->backing, d->indices, (size_t)ibo_bytes);
    for (uint32_t i = 0; i < desc.ntextures; i++) {
        const gpu3d_texture_t *t = &d->texture[i];
        uint8_t *dst = (uint8_t *)B_cache.tex[i].obj.backing;
        uint32_t tp = desc.texture[i].pitch;
        uint32_t row = t->width * 4u;
        for (uint32_t y = 0; y < t->height; y++) {
            memcpy(dst + (size_t)y * tp, t->data + (size_t)y * t->pitch, row);
            /* Keep row padding and the overfetch tail deterministic. */
            if (tp > row) memset(dst + (size_t)y * tp + row, 0, tp - row);
        }
        memset(dst + (size_t)tp * t->height, 0, 64u);
    }

    uint32_t batch_words = 0;
    if (!intelgpu_3d_build_draw_batch(&desc, &layout, (uint32_t *)batch_obj->backing,
                                      batch_obj->bytes / 4u, &batch_words,
                                      why, sizeof why)) {
        set_status("Intel 3D batch build failed: %s", why);
        return false;
    }

    __sync_synchronize();
    bool submitted = intelgpu_cmd_submit_batch((const uint32_t *)batch_obj->backing,
                                               batch_words, INTELGPU_3D_SUBMIT_TIMEOUT_MS);
    if (!submitted) {
        /* Conservative: GPU may still reference these GTT pages after a timeout
         * or unconfirmed reset. Keep them pinned and fault the backend until a
         * later init() re-verifies the engine. */
        B_failed_submits++;
        uint32_t pinned = cache_pin_all();
        B_state = ST_FAULTED;
        set_status("Intel 3D submit failed/unconfirmed; %u GTT objects pinned; CPU fallback retained",
                   pinned);
        return false;
    }

    for (uint32_t y = 0; y < desc.height; y++) {
        memcpy(d->color + (size_t)y * d->color_pitch,
               (const uint8_t *)color_obj->backing + (size_t)y * desc.color_pitch,
               (size_t)d->width * 4u);
        if (desc.has_depth) {
            memcpy((uint8_t *)d->depth + (size_t)y * d->depth_pitch,
                   (const uint8_t *)depth_obj->backing + (size_t)y * desc.depth_pitch,
                   (size_t)d->width * 4u);
        }
    }
    __sync_synchronize();
    if (!B_selftest_active) {
        B_completed++;
        set_status("Intel 3D draw OK (completed=%u fence=%08x)", B_completed,
                   intelgpu_cmd_last_fence());
    }
    return true;
}

/* ---------------- deterministic hardware self-test ---------------- */
#define SELFTEST_W 16u
#define SELFTEST_H 16u
#define SELFTEST_PITCH (SELFTEST_W * 4u)
#define SELFTEST_SENTINEL 0x00112233u

static uint8_t st_color[SELFTEST_W * SELFTEST_H * 4u];
static float st_depth[SELFTEST_W * SELFTEST_H];
static float st_vertices[3][4] = {
    { -1.0f, -1.0f, 0.5f, 1.0f },
    {  3.0f, -1.0f, 0.5f, 1.0f },
    { -1.0f,  3.0f, 0.5f, 1.0f }
};
static uint16_t st_indices[3] = { 0, 1, 2 };
static uint32_t st_vs[16], st_ps[16];
static uint32_t st_vs_n, st_ps_n;

static void st_build_shaders(void) {
    /* VS: DCL input0, DCL output0, MOV output0, input0; END. */
    static const uint32_t vs[] = {
        0xFFFE0300u,
        0x0200001Fu, 0x80000005u, 0x900F0000u,
        0x0200001Fu, 0x80000000u, 0xE00F0000u,
        0x02000001u, 0xE00F0000u, 0x90E40000u,
        0x0000FFFFu
    };
    /* PS: DCL color0, DEF c0=(0.25,0.5,0.75,1.0), MOV color0,c0; END. */
    static const uint32_t ps[] = {
        0xFFFF0300u,
        0x0200001Fu, 0x80000000u, 0x800F0800u,
        0x05000051u, 0xA00F0000u, 0x3E800000u, 0x3F000000u, 0x3F400000u, 0x3F800000u,
        0x02000001u, 0x800F0800u, 0xA0E40000u,
        0x0000FFFFu
    };
    memcpy(st_vs, vs, sizeof vs);
    memcpy(st_ps, ps, sizeof ps);
    st_vs_n = (uint32_t)ARRAY_LEN(vs);
    st_ps_n = (uint32_t)ARRAY_LEN(ps);
}
static bool st_check_color(uint32_t *mismatches, uint32_t *first_x, uint32_t *first_y, uint32_t *first_word) {
    uint32_t bad = 0;
    for (uint32_t y = 0; y < SELFTEST_H; y++) {
        const uint32_t *row = (const uint32_t *)(const void *)(st_color + (size_t)y * SELFTEST_PITCH);
        for (uint32_t x = 0; x < SELFTEST_W; x++) {
            uint32_t w = row[x];
            int r = (int)(w & 0xFFu), g = (int)((w >> 8) & 0xFFu);
            int b = (int)((w >> 16) & 0xFFu), a = (int)((w >> 24) & 0xFFu);
            if (r < 62 || r > 66 || g < 126 || g > 130 || b < 190 || b > 194 || a < 253) {
                if (!bad) { *first_x = x; *first_y = y; *first_word = w; }
                bad++;
            }
        }
    }
    *mismatches = bad;
    return bad == 0;
}
static bool st_check_depth(uint32_t *mismatches, uint32_t *first_x, uint32_t *first_y, float *first_value) {
    uint32_t bad = 0;
    for (uint32_t y = 0; y < SELFTEST_H; y++) {
        const float *row = (const float *)(const void *)((const uint8_t *)st_depth + (size_t)y * SELFTEST_PITCH);
        for (uint32_t x = 0; x < SELFTEST_W; x++) {
            float v = row[x];
            if (!(v >= 0.49f && v <= 0.51f)) {
                if (!bad) { *first_x = x; *first_y = y; *first_value = v; }
                bad++;
            }
        }
    }
    *mismatches = bad;
    return bad == 0;
}
static void st_fill_sentinel(void) {
    for (uint32_t i = 0; i < SELFTEST_W * SELFTEST_H; i++) {
        ((uint32_t *)(void *)st_color)[i] = SELFTEST_SENTINEL;
        st_depth[i] = 1.0f;
    }
}
static bool st_make_draw(gpu3d_draw_t *d, bool depth) {
    memset(d, 0, sizeof *d);
    st_build_shaders();
    d->width = SELFTEST_W; d->height = SELFTEST_H;
    d->color_pitch = SELFTEST_PITCH;
    d->depth_pitch = depth ? SELFTEST_PITCH : 0u;
    d->color = st_color;
    d->depth = depth ? st_depth : NULL;
    d->bgra = false;
    d->vertices = &st_vertices[0][0];
    d->nvertices = 3;
    d->input_slots = 1;
    d->input_mask = 1;
    d->indices = st_indices;
    d->nindices = 3;
    d->strip = false;
    d->vx = 0; d->vy = 0; d->vw = SELFTEST_W; d->vh = SELFTEST_H;
    d->minz = 0.0f; d->maxz = 1.0f;
    d->depth_test = depth; d->depth_write = depth;
    d->front_ccw = true;
    d->depth_func = 1;                 /* D3D LESS */
    d->cull = 1;                       /* none */
    d->color_mask = 15;
    d->blend = false;
    d->src_blend = 2; d->dst_blend = 1; d->blend_op = 1;
    d->src_alpha = 2; d->dst_alpha = 1; d->alpha_op = 1;
    d->vs.words = st_vs; d->vs.nwords = st_vs_n; d->vs.serial = 1;
    d->ps.words = st_ps; d->ps.nwords = st_ps_n; d->ps.serial = 1;
    return true;
}

bool intelgpu_3d_selftest_internal(void) {
    if (B_selftest_active) return false;
    B_selftest_attempted = true;
    B_selftest_passed = false;
    B_selftest_active = true;
    char fail[160] = "";
    bool ok = true;

    gpu3d_draw_t d;
    /* 1. Solid-colour full-target triangle, no depth. */
    st_fill_sentinel();
    st_make_draw(&d, false);
    if (!draw_execute(&d)) {
        snprintf(fail, sizeof fail, "colour draw failed (%s)", B_status);
        ok = false;
    } else {
        uint32_t bad, fx = 0, fy = 0, fw = 0;
        if (!st_check_color(&bad, &fx, &fy, &fw)) {
            snprintf(fail, sizeof fail, "colour mismatch at (%u,%u): got %08x, %u/%u pixels wrong",
                     fx, fy, fw, bad, SELFTEST_W * SELFTEST_H);
            ok = false;
        }
    }
    /* 2. Depth-write check on the same geometry. */
    if (ok) {
        st_fill_sentinel();
        st_make_draw(&d, true);
        if (!draw_execute(&d)) {
            snprintf(fail, sizeof fail, "depth draw failed (%s)", B_status);
            ok = false;
        } else {
            uint32_t bad, fx = 0, fy = 0;
            float fv = 0.0f;
            uint32_t cbad, cfx = 0, cfy = 0, cfw = 0;
            if (!st_check_color(&cbad, &cfx, &cfy, &cfw)) {
                snprintf(fail, sizeof fail, "depth-draw colour mismatch at (%u,%u): got %08x", cfx, cfy, cfw);
                ok = false;
            } else if (!st_check_depth(&bad, &fx, &fy, &fv)) {
                snprintf(fail, sizeof fail, "depth mismatch at (%u,%u): got %.4f, %u/%u pixels wrong",
                         fx, fy, fv, bad, SELFTEST_W * SELFTEST_H);
                ok = false;
            }
        }
    }
    B_selftest_active = false;
    B_selftest_passed = ok;
    if (ok) {
        set_selftest_status("Intel 3D self-test PASSED: colour + depth (%ux%u), fence=%08x",
                            SELFTEST_W, SELFTEST_H, intelgpu_cmd_last_fence());
    } else {
        set_selftest_status("Intel 3D self-test FAILED: %s", fail[0] ? fail : "unknown failure");
        set_status("%s", B_selftest_status);
    }
    return ok;
}

static bool intel_draw(const gpu3d_draw_t *d) {
    if (!intelgpu_3d_available_internal()) return false;
    return draw_execute(d);
}

const gpu3d_backend_t gpu3d_intel_backend = {
    "Intel Gen9 GPU",
    intel_init,
    intel_available,
    intel_float_depth,
    intel_completed,
    intel_draw
};
