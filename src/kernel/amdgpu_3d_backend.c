/* AMD GCN1..GCN4 (GFX6/7/8) 3D state encoder + gpu3d_backend_t front end.
 * Pure packet/resource builders are host-testable; the runtime backend only
 * advertises itself after a real GPU self-test succeeds.  Physical hardware
 * validation remains outstanding and the CPU renderer is always the fallback. */
#include "kernel.h"
#include "gpu.h"
#include "gpu3d.h"
#include "amdgpu_internal.h"
#include "amdgpu_3d_backend.h"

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
uint32_t amdgpu_3d_align256(uint32_t v) { return (v + 255u) & ~255u; }
uint32_t amdgpu_3d_staging_pitch(uint32_t width) {
    uint64_t bytes = (uint64_t)width * 4u;
    if (bytes > 0xFFFFFF00ull) return 0;
    return amdgpu_3d_align256((uint32_t)bytes);
}

/* ---------------- D3D -> GCN maps ---------------- */
bool amdgpu_3d_map_compare(uint32_t d3d_compare, uint32_t *gcn_compare) {
    if (!gcn_compare) return false;
    if (d3d_compare == 0u || d3d_compare == 8u) { *gcn_compare = 7u; return true; } /* ALWAYS */
    if (d3d_compare >= 1u && d3d_compare <= 7u) { *gcn_compare = d3d_compare - 1u; return true; }
    return false;
}
bool amdgpu_3d_map_blend_factor(uint32_t d3d, uint32_t *gcn) {
    /* D3D9/D3D10 factors usable by the WRLD GPU draw path (1..11). */
    if (!gcn || d3d < 1u || d3d > 11u) return false;
    *gcn = d3d - 1u; /* GCN BlendOp ZERO=0..SRC_ALPHA_SATURATE=10 */
    return true;
}
bool amdgpu_3d_map_blend_op(uint32_t d3d_op, uint32_t *gcn_op) {
    if (!gcn_op) return false;
    switch (d3d_op) {
    case 1u: *gcn_op = 0u; return true; /* ADD -> COMB_DST_PLUS_SRC */
    case 2u: *gcn_op = 1u; return true; /* SUBTRACT (src-dst) -> SRC_MINUS_DST */
    case 3u: *gcn_op = 4u; return true; /* REV_SUBTRACT (dst-src) -> DST_MINUS_SRC */
    default: return false;
    }
}
bool amdgpu_3d_map_address(uint32_t d3d_address, uint32_t *gcn_clamp) {
    if (!gcn_clamp) return false;
    switch (d3d_address) {
    case 1u: *gcn_clamp = 0u; return true; /* WRAP */
    case 2u: *gcn_clamp = 1u; return true; /* MIRROR */
    case 3u: *gcn_clamp = 2u; return true; /* CLAMP -> CLAMP_LAST_TEXEL */
    case 4u: *gcn_clamp = 6u; return true; /* BORDER -> CLAMP_BORDER */
    case 5u: *gcn_clamp = 3u; return true; /* MIRROR_ONCE -> MIRROR_ONCE_LAST_TEXEL */
    default: return false;
    }
}
bool amdgpu_3d_border_type(uint32_t packed_argb, uint32_t *type) {
    if (!type) return false;
    if (packed_argb == 0x00000000u) { *type = 0u; return true; } /* transparent black */
    if (packed_argb == 0xFF000000u) { *type = 1u; return true; } /* opaque black */
    if (packed_argb == 0xFFFFFFFFu) { *type = 2u; return true; } /* opaque white */
    return false;
}

static bool f256_power2(uint32_t v) { return v && !(v & (v - 1u)); }

/* Scan the GB_TILE_MODE0..31 register table for a linear-aligned entry.
 * Firmware normally programs these registers; if no usable entry exists the
 * backend refuses to claim 3D instead of guessing a tile mode. */
bool amdgpu_3d_scan_linear_tile_mode(const uint32_t modes[32], uint32_t *index) {
    if (!modes || !index) return false;
    for (uint32_t i = 0; i < 32u; i++) {
        uint32_t m = modes[i];
        if (((m >> 2) & 0xFu) == 1u /* ARRAY_LINEAR_ALIGNED */ &&
            ((m >> 11) & 0x7u) == 0u && ((m >> 25) & 0x3u) == 0u) {
            *index = i;
            return true;
        }
    }
    return false;
}

/* ---------------- draw validation ---------------- */
bool amdgpu_3d_validate_draw(const gpu3d_draw_t *d, char *why, size_t why_cap) {
    if (why && why_cap) why[0] = 0;
    if (!d) return set_why(why, why_cap, "null draw");
    if (d->ntextures > AMDGPU_3D_TEXTURES)
        return set_why(why, why_cap, "more than two textures are unsupported");
    for (uint32_t i = 0; i < d->ntextures; i++) {
        const gpu3d_texture_t *t = &d->texture[i];
        if (!t->data || !t->width || !t->height || t->width > AMDGPU_3D_MAX_DIM ||
            t->height > AMDGPU_3D_MAX_DIM || t->pitch < t->width * 4u)
            return set_why(why, why_cap, "invalid texture dimensions/pitch");
        if (t->address_u < 1u || t->address_u > 5u ||
            t->address_v < 1u || t->address_v > 5u)
            return set_why(why, why_cap, "unsupported texture address mode");
        if (t->address_u == 4u || t->address_v == 4u) {
            uint32_t bt;
            if (!amdgpu_3d_border_type(t->border, &bt))
                return set_why(why, why_cap, "unsupported border colour (only 0/1 transparent/opaque black/white)");
        }
    }
    if (!d->color || !d->vertices || !d->indices) return set_why(why, why_cap, "missing buffer");
    if (!d->width || !d->height || d->width > AMDGPU_3D_MAX_DIM || d->height > AMDGPU_3D_MAX_DIM)
        return set_why(why, why_cap, "dimensions out of range");
    if (d->color_pitch < d->width * 4u) return set_why(why, why_cap, "color pitch too small");
    if (d->depth && d->depth_pitch < d->width * 4u) return set_why(why, why_cap, "depth pitch too small");
    if (!d->vs.words || !d->ps.words || !d->vs.nwords || !d->ps.nwords ||
        d->vs.nwords > 65536u || d->ps.nwords > 65536u)
        return set_why(why, why_cap, "missing or oversized shader stream");
    if (!d->input_slots || d->input_slots > AMDGPU_3D_MAX_INPUT_SLOTS)
        return set_why(why, why_cap, "input_slots out of range");
    if (!d->input_mask) return set_why(why, why_cap, "empty input_mask");
    if (((uint64_t)d->input_mask >> d->input_slots) != 0)
        return set_why(why, why_cap, "input_mask exceeds input_slots");
    if (!d->nvertices || d->nvertices > AMDGPU_3D_MAX_VERTICES)
        return set_why(why, why_cap, "nvertices out of range");
    if (d->nindices < 3u || d->nindices > AMDGPU_3D_MAX_INDICES)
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
        if (!amdgpu_3d_map_blend_factor(d->src_blend, &tmp) ||
            !amdgpu_3d_map_blend_factor(d->dst_blend, &tmp) ||
            !amdgpu_3d_map_blend_factor(d->src_alpha, &tmp) ||
            !amdgpu_3d_map_blend_factor(d->dst_alpha, &tmp) ||
            !amdgpu_3d_map_blend_op(d->blend_op, &tmp) ||
            !amdgpu_3d_map_blend_op(d->alpha_op, &tmp))
            return set_why(why, why_cap, "invalid blend state");
    }
    for (uint32_t i = 0; i < d->nindices; i++)
        if (d->indices[i] >= d->nvertices) return set_why(why, why_cap, "index out of range");
    if (d->depth) {
        if (d->depth_pitch < d->width * 4u) return set_why(why, why_cap, "depth pitch too small");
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

/* ---------------- shader program compilation ---------------- */
bool amdgpu_3d_compile_program(const gpu3d_draw_t *d, int gen,
                               uint32_t *vs_words, uint32_t vs_cap_words,
                               uint32_t *ps_words, uint32_t ps_cap_words,
                               amdgpu_3d_program_t *prog,
                               char *why, size_t why_cap) {
    if (why && why_cap) why[0] = 0;
    if (!d || !vs_words || !vs_cap_words || !ps_words || !ps_cap_words || !prog)
        return set_why(why, why_cap, "invalid compile arguments");
    memset(prog, 0, sizeof *prog);
    if (!d->vw || !d->vh) return set_why(why, why_cap, "zero viewport");
    if (!d->input_slots || d->input_slots > AMDGPU_3D_MAX_INPUT_SLOTS)
        return set_why(why, why_cap, "input_slots out of range");
    if (gen < 1 || gen > 4) return set_why(why, why_cap, "generation out of GCN1..GCN4");
    float vp_consts[2] = { 1.0f / (float)d->vw, 1.0f / (float)d->vh };
    amdgpu_isa_meta_t vmeta, pmeta;
    uint32_t vs_nw = 0, ps_nw = 0;
    if (!amdgpu_isa_compile(&d->vs, false, gen, vp_consts, NULL, 0,
                            vs_words, vs_cap_words, &vs_nw, &vmeta, why, why_cap))
        return false;
    if (!amdgpu_isa_compile(&d->ps, true, gen, NULL,
                            vmeta.vs_varying_semantics, vmeta.vs_varying_count,
                            ps_words, ps_cap_words, &ps_nw, &pmeta, why, why_cap))
        return false;
    if (!vs_nw || !ps_nw) return set_why(why, why_cap, "empty compiled shader");
    if (pmeta.max_texture > d->ntextures)
        return set_why(why, why_cap, "pixel shader sampler exceeds draw textures");
    if (vmeta.input_count > d->input_slots)
        return set_why(why, why_cap, "vertex shader input exceeds input_slots");
    for (uint32_t i = 0; i < vmeta.vs_varying_count; i++) {
        if (vmeta.vs_varying_semantics[i] >= AMDGPU_ISA_MAX_SEMANTICS)
            return set_why(why, why_cap, "vertex varying semantic overflow");
    }
    if (pmeta.ps_varying_count > AMDGPU_ISA_MAX_SEMANTICS)
        return set_why(why, why_cap, "pixel input semantic overflow");
    if (pmeta.ps_num_interp > 32u)
        return set_why(why, why_cap, "too many pixel inputs");

    uint32_t vs_bytes = vs_nw * 4u, ps_bytes = ps_nw * 4u;
    if (vs_bytes > 0x3FFFFF00u || ps_bytes > 0x3FFFFF00u)
        return set_why(why, why_cap, "shader too large");
    prog->vs_nwords = vs_nw; prog->ps_nwords = ps_nw;
    prog->vs_bytes = vs_bytes; prog->ps_bytes = ps_bytes;
    prog->vs_padded_bytes = amdgpu_3d_align256(vs_bytes);
    prog->ps_padded_bytes = amdgpu_3d_align256(ps_bytes);
    prog->ps_offset_bytes = prog->vs_padded_bytes;
    if (prog->ps_offset_bytes > 0x7FFFFF00u)
        return set_why(why, why_cap, "shader buffer too large");
    prog->shader_buffer_bytes = prog->ps_offset_bytes + prog->ps_padded_bytes;
    prog->vs_meta = vmeta; prog->ps_meta = pmeta;
    prog->vs_user_sgprs = vmeta.user_sgprs;
    prog->ps_user_sgprs = pmeta.user_sgprs;
    prog->ps_tex_count = pmeta.max_texture;
    prog->vs_varying_count = vmeta.vs_varying_count;
    prog->ps_varying_count = pmeta.ps_varying_count;
    prog->ps_num_interp = pmeta.ps_num_interp;
    for (uint32_t i = 0; i < vmeta.vs_varying_count && i < AMDGPU_ISA_MAX_SEMANTICS; i++)
        prog->vs_varying_semantics[i] = vmeta.vs_varying_semantics[i];
    for (uint32_t i = 0; i < pmeta.ps_varying_count && i < AMDGPU_ISA_MAX_SEMANTICS; i++) {
        prog->ps_varying_semantics[i] = pmeta.ps_varying_semantics[i];
        prog->ps_input_offset[i] = pmeta.ps_varying_offsets[i];
    }
    return true;
}
bool amdgpu_3d_pack_shader_code(const amdgpu_3d_program_t *prog,
                                const uint32_t *vs_words, const uint32_t *ps_words,
                                void *dst, uint32_t dst_bytes) {
    if (!prog || !vs_words || !ps_words || !dst) return false;
    if (prog->shader_buffer_bytes > dst_bytes) return false;
    if ((prog->vs_nwords * 4u) > prog->vs_padded_bytes ||
        (prog->ps_nwords * 4u) > prog->ps_padded_bytes) return false;
    if (prog->ps_offset_bytes + prog->ps_bytes > dst_bytes) return false;
    uint8_t *out = (uint8_t *)dst;
    memset(out, 0, prog->shader_buffer_bytes);
    memcpy(out, vs_words, prog->vs_bytes);
    memcpy(out + prog->ps_offset_bytes, ps_words, prog->ps_bytes);
    return true;
}
void amdgpu_3d_desc_from_draw(const gpu3d_draw_t *d, const amdgpu_3d_program_t *prog,
                              uint32_t tile_mode_index,
                              amdgpu_3d_state_desc_t *desc) {
    if (!desc) return;
    memset(desc, 0, sizeof *desc);
    if (!d) return;
    desc->width = d->width; desc->height = d->height;
    desc->color_pitch = amdgpu_3d_staging_pitch(d->width);
    desc->depth_pitch = d->depth ? amdgpu_3d_staging_pitch(d->width) : 0u;
    desc->vx = d->vx; desc->vy = d->vy; desc->vw = d->vw; desc->vh = d->vh;
    desc->minz = d->minz; desc->maxz = d->maxz;
    desc->has_depth = d->depth != NULL;
    desc->depth_test = desc->has_depth && d->depth_test;
    desc->depth_write = desc->has_depth && d->depth_write;
    desc->bgra = d->bgra; desc->blend = d->blend; desc->strip = d->strip;
    desc->front_ccw = d->front_ccw;
    desc->depth_func = d->depth_func; desc->cull = d->cull;
    desc->color_mask = d->color_mask & 15u;
    desc->src_blend = d->src_blend; desc->dst_blend = d->dst_blend;
    desc->blend_op = d->blend_op;
    desc->src_alpha = d->src_alpha; desc->dst_alpha = d->dst_alpha;
    desc->alpha_op = d->alpha_op;
    desc->input_slots = d->input_slots;
    desc->nvertices = d->nvertices; desc->nindices = d->nindices;
    desc->ntextures = d->ntextures > AMDGPU_3D_TEXTURES ? AMDGPU_3D_TEXTURES : d->ntextures;
    desc->tile_mode_index = tile_mode_index;
    for (uint32_t i = 0; i < desc->ntextures; i++) {
        const gpu3d_texture_t *t = &d->texture[i];
        amdgpu_3d_texture_desc_t *td = &desc->texture[i];
        td->width = t->width; td->height = t->height;
        td->pitch = amdgpu_3d_staging_pitch(t->width);
        td->address_u = t->address_u; td->address_v = t->address_v;
        td->border = t->border; td->linear = t->linear; td->bgra = t->bgra;
    }
    if (prog) desc->prog = *prog;
}

/* ---------------- resource descriptor builders ---------------- */
void amdgpu_3d_build_vbuf_rsrc(uint32_t out[4], uint64_t va,
                               uint32_t stride, uint32_t num_records) {
    if (!out) return;
    memset(out, 0, 16);
    out[0] = (uint32_t)va;
    out[1] = (uint32_t)((va >> 32) & 0xFFFFu) | ((stride & 0x3FFFu) << 16);
    out[2] = num_records;
    out[3] = 4u | (5u << 3) | (6u << 6) | (7u << 9) | /* DST_SEL = RGBA */
             (7u << 12) | (14u << 15);                 /* FLOAT, 32_32_32_32 */
}
void amdgpu_3d_build_img_rsrc(uint32_t out[8], uint64_t va,
                              uint32_t width, uint32_t height, bool bgra,
                              uint32_t tile_mode_index, int gen) {
    (void)gen;
    if (!out) return;
    memset(out, 0, 32);
    uint32_t w = width ? width - 1u : 0u;
    uint32_t h = height ? height - 1u : 0u;
    out[0] = (uint32_t)va;
    out[1] = (uint32_t)((va >> 32) & 0xFFu) | (10u << 20); /* 8_8_8_8 UNORM */
    out[2] = (w & 0x3FFFu) | ((h & 0x3FFFu) << 14) | (4u << 28); /* PERF_MOD 4 */
    uint32_t sel = bgra ? (6u | (5u << 3) | (4u << 6) | (7u << 9))
                        : (4u | (5u << 3) | (6u << 6) | (7u << 9));
    out[3] = sel | ((tile_mode_index & 0x1Fu) << 20) | (9u << 28); /* 2D */
    out[4] = 0;
    out[5] = 0;
    out[6] = 0;
    out[7] = 0;
}
void amdgpu_3d_build_sampler_rsrc(uint32_t out[4], bool linear,
                                  uint32_t address_u, uint32_t address_v,
                                  uint32_t border, int gen) {
    if (!out) return;
    memset(out, 0, 16);
    uint32_t cu = 2u, cv = 2u; /* clamp last texel default */
    if (!amdgpu_3d_map_address(address_u, &cu)) cu = 2u;
    if (!amdgpu_3d_map_address(address_v, &cv)) cv = 2u;
    uint32_t cz = 2u;
    uint32_t btype = 0;
    if (address_u == 4u || address_v == 4u) {
        if (!amdgpu_3d_border_type(border, &btype)) btype = 0;
    }
    uint32_t w0 = (cu & 7u) | ((cv & 7u) << 3) | ((cz & 7u) << 6) |
                  (1u << 28) | /* DISABLE_CUBE_WRAP */
                  ((!linear) ? (1u << 27) : 0u) | /* TRUNC_COORD for point */
                  ((gen >= 3) ? (1u << 31) : 0u); /* COMPAT_MODE on GFX8 */
    uint32_t w1 = 0xF00000u; /* MAX_LOD = 15.0 fixed 8.8 */
    uint32_t w2 = ((linear ? 1u : 0u) << 20) | ((linear ? 1u : 0u) << 22) |
                  (1u << 29) | /* DISABLE_LSB_CEIL (GFX6..GFX8) */
                  (1u << 30) | /* FILTER_PREC_FIX */
                  ((gen >= 3) ? (1u << 31) : 0u); /* ANISO_OVERRIDE */
    uint32_t w3 = (btype & 3u) << 30;
    out[0] = w0; out[1] = w1; out[2] = w2; out[3] = w3;
}
uint32_t amdgpu_3d_shader_rsrc1(const amdgpu_isa_meta_t *m, bool pixel, int gen) {
    (void)pixel; (void)gen;
    if (!m) return 0;
    uint32_t vgprs = m->vgpr_used ? m->vgpr_used : 4u;
    uint32_t sgprs = m->sgpr_used ? m->sgpr_used : 8u;
    uint32_t r = ((vgprs - 1u) / 4u) & 0x3Fu;
    r |= (((sgprs - 1u) / 8u) & 0xFu) << 6;
    r |= (1u << 21); /* DX10_CLAMP */
    return r;
}
uint32_t amdgpu_3d_shader_rsrc2(const amdgpu_isa_meta_t *m, bool pixel) {
    (void)pixel;
    if (!m) return 0;
    uint32_t us = m->user_sgprs > 31u ? 31u : m->user_sgprs;
    return (us & 0x1Fu) << 1;
}
static uint32_t amdgpu_3d_shader_rsrc3(void) { return 0x003FFFFFu; }
/* ---------------- PM4 writer ---------------- */
void amdgpu_3d_writer_init(amdgpu_3d_writer_t *w, uint32_t *words, uint32_t cap_words) {
    if (!w) return;
    w->words = words;
    w->cap = words ? cap_words : 0u;
    w->n = 0;
    w->error = (!words || !cap_words);
}
bool amdgpu_3d_writer_ok(const amdgpu_3d_writer_t *w) {
    return w && !w->error;
}
static void wput(amdgpu_3d_writer_t *w, uint32_t v) {
    if (!w || w->error) return;
    if (w->n >= w->cap) { w->error = true; return; }
    w->words[w->n++] = v;
}
static uint32_t pkt3_hdr(uint32_t opcode, uint32_t count) {
    return 0xC0000000u | ((count & 0x3FFFu) << 16) | ((opcode & 0xFFu) << 8);
}
static void emit_set_reg(amdgpu_3d_writer_t *w, uint32_t opcode,
                         uint32_t block_base, uint32_t reg_byte,
                         const uint32_t *vals, uint32_t n) {
    if (!w || w->error) return;
    if (!vals || !n || reg_byte < block_base || (reg_byte & 3u) ||
        ((reg_byte - block_base) & 3u)) { w->error = true; return; }
    uint32_t off = (reg_byte - block_base) >> 2;
    wput(w, pkt3_hdr(opcode, n)); /* payload = 1 reg offset + n values */
    wput(w, off);
    for (uint32_t i = 0; i < n; i++) wput(w, vals[i]);
}
void amdgpu_3d_emit_set_context(amdgpu_3d_writer_t *w, uint32_t reg_byte,
                                const uint32_t *vals, uint32_t n) {
    emit_set_reg(w, 0x69u, AMDGPU_3D_CTX_REG_BASE, reg_byte, vals, n);
}
void amdgpu_3d_emit_set_sh(amdgpu_3d_writer_t *w, uint32_t reg_byte,
                           const uint32_t *vals, uint32_t n) {
    emit_set_reg(w, 0x76u, AMDGPU_3D_SH_REG_BASE, reg_byte, vals, n);
}
void amdgpu_3d_emit_set_config(amdgpu_3d_writer_t *w, uint32_t reg_byte,
                               const uint32_t *vals, uint32_t n) {
    emit_set_reg(w, 0x68u, AMDGPU_3D_CFG_REG_BASE, reg_byte, vals, n);
}
void amdgpu_3d_emit_set_uconfig(amdgpu_3d_writer_t *w, uint32_t reg_byte,
                                const uint32_t *vals, uint32_t n) {
    emit_set_reg(w, 0x79u, AMDGPU_3D_UCFG_REG_BASE, reg_byte, vals, n);
}
void amdgpu_3d_emit_context_control(amdgpu_3d_writer_t *w) {
    /* PKT3_CONTEXT_CONTROL: update load enables + shadow enables (both bit31). */
    wput(w, pkt3_hdr(0x28u, 1u));
    wput(w, 0x80000000u);
    wput(w, 0x80000000u);
}
void amdgpu_3d_emit_index_type(amdgpu_3d_writer_t *w, uint32_t index_type) {
    wput(w, pkt3_hdr(0x2Au, 0));
    wput(w, index_type);
}
void amdgpu_3d_emit_num_instances(amdgpu_3d_writer_t *w, uint32_t instances) {
    wput(w, pkt3_hdr(0x2Fu, 0));
    wput(w, instances);
}
void amdgpu_3d_emit_draw_index_2(amdgpu_3d_writer_t *w, uint32_t index_max,
                                 uint64_t index_va, uint32_t count) {
    wput(w, pkt3_hdr(0x27u, 4));
    wput(w, index_max);
    wput(w, (uint32_t)index_va);
    wput(w, (uint32_t)(index_va >> 32));
    wput(w, count);
    wput(w, 0u); /* DI_SRC_SEL_DMA */
}

/* ---------------- full PM4 draw batch ---------------- */
bool amdgpu_3d_build_draw_batch(const amdgpu_3d_state_desc_t *desc,
                                const amdgpu_3d_gpu_layout_t *gpu,
                                int gen, uint32_t *batch,
                                uint32_t batch_cap_words,
                                uint32_t *out_nwords,
                                char *why, size_t why_cap) {
    if (why && why_cap) why[0] = 0;
    if (out_nwords) *out_nwords = 0;
    if (!desc || !gpu || !batch || !batch_cap_words || !out_nwords)
        return set_why(why, why_cap, "invalid batch arguments");
    if (gen < 1 || gen > 4) return set_why(why, why_cap, "generation out of range");
    if (!desc->width || !desc->height || desc->width > AMDGPU_3D_MAX_DIM ||
        desc->height > AMDGPU_3D_MAX_DIM)
        return set_why(why, why_cap, "bad dimensions");
    if (!desc->color_pitch || (desc->color_pitch & 255u) ||
        desc->color_pitch < desc->width * 4u || desc->color_pitch > 0x40000u)
        return set_why(why, why_cap, "bad color pitch");
    if (!desc->vw || !desc->vh || desc->vx > desc->width || desc->vy > desc->height ||
        desc->vw > desc->width - desc->vx || desc->vh > desc->height - desc->vy)
        return set_why(why, why_cap, "bad viewport");
    if (!(desc->minz >= 0.0f && desc->maxz <= 1.0f && desc->minz <= desc->maxz))
        return set_why(why, why_cap, "bad depth range");
    if (desc->ntextures > AMDGPU_3D_TEXTURES || desc->prog.ps_tex_count > AMDGPU_3D_TEXTURES ||
        desc->prog.ps_tex_count > desc->ntextures)
        return set_why(why, why_cap, "bad texture count");
    if (!gpu->color_va || (gpu->color_va >> 40) ||
        !gpu->vbo_va || (gpu->vbo_va >> 40) ||
        !gpu->ibo_va || (gpu->ibo_va >> 40) ||
        !gpu->shader_va || (gpu->shader_va >> 40))
        return set_why(why, why_cap, "GPU address out of 40-bit range");
    if (desc->has_depth && (!gpu->depth_va || (gpu->depth_va >> 40)))
        return set_why(why, why_cap, "depth GPU address out of range");
    for (uint32_t i = 0; i < desc->prog.ps_tex_count; i++) {
        if (!gpu->texture_va[i] || (gpu->texture_va[i] >> 40))
            return set_why(why, why_cap, "texture GPU address out of range");
        if (!desc->texture[i].width || !desc->texture[i].height ||
            desc->texture[i].width > AMDGPU_3D_MAX_DIM ||
            desc->texture[i].height > AMDGPU_3D_MAX_DIM)
            return set_why(why, why_cap, "bad texture dimensions");
    }
    uint32_t tmp;
    if (!amdgpu_3d_map_compare(desc->depth_func, &tmp))
        return set_why(why, why_cap, "bad depth compare");
    if (desc->blend) {
        if (!amdgpu_3d_map_blend_factor(desc->src_blend, &tmp) ||
            !amdgpu_3d_map_blend_factor(desc->dst_blend, &tmp) ||
            !amdgpu_3d_map_blend_factor(desc->src_alpha, &tmp) ||
            !amdgpu_3d_map_blend_factor(desc->dst_alpha, &tmp) ||
            !amdgpu_3d_map_blend_op(desc->blend_op, &tmp) ||
            !amdgpu_3d_map_blend_op(desc->alpha_op, &tmp))
            return set_why(why, why_cap, "bad blend state");
    }
    if (desc->input_slots > AMDGPU_3D_MAX_INPUT_SLOTS || !desc->input_slots ||
        !desc->nvertices || desc->nvertices > AMDGPU_3D_MAX_VERTICES ||
        !desc->nindices || desc->nindices > AMDGPU_3D_MAX_INDICES)
        return set_why(why, why_cap, "bad geometry counts");
    uint32_t stride = desc->input_slots * 16u;
    if (stride > 0x3FFFu) return set_why(why, why_cap, "vertex stride too large");

    amdgpu_3d_writer_t w;
    amdgpu_3d_writer_init(&w, batch, batch_cap_words);
    const amdgpu_3d_program_t *p = &desc->prog;
    uint64_t vs_va = gpu->shader_va;
    uint64_t ps_va = gpu->shader_va + p->ps_offset_bytes;

    /* Context load/shadow enables, then state programming. */
    amdgpu_3d_emit_context_control(&w);

    /* 1. Shader program registers and user data (SH block). */
    if (gen >= 2) {
        uint32_t vals[2] = { amdgpu_3d_shader_rsrc3(), 0u };
        amdgpu_3d_emit_set_sh(&w, 0x0B118u, vals, 2); /* RSRC3_VS, LATE_ALLOC_VS */
        uint32_t ps3 = amdgpu_3d_shader_rsrc3();
        amdgpu_3d_emit_set_sh(&w, 0x0B01Cu, &ps3, 1); /* RSRC3_PS */
    }
    {
        uint32_t vsr[4];
        vsr[0] = (uint32_t)(vs_va >> 8);
        vsr[1] = (uint32_t)((vs_va >> 40) & 0xFFu);
        vsr[2] = amdgpu_3d_shader_rsrc1(&p->vs_meta, false, gen);
        vsr[3] = amdgpu_3d_shader_rsrc2(&p->vs_meta, false);
        amdgpu_3d_emit_set_sh(&w, 0x0B120u, vsr, 4);
        uint32_t psr[4];
        psr[0] = (uint32_t)(ps_va >> 8);
        psr[1] = (uint32_t)((ps_va >> 40) & 0xFFu);
        psr[2] = amdgpu_3d_shader_rsrc1(&p->ps_meta, true, gen);
        psr[3] = amdgpu_3d_shader_rsrc2(&p->ps_meta, true);
        amdgpu_3d_emit_set_sh(&w, 0x0B020u, psr, 4);
    }
    {
        uint32_t vb[4];
        amdgpu_3d_build_vbuf_rsrc(vb, gpu->vbo_va, stride, desc->nvertices);
        amdgpu_3d_emit_set_sh(&w, 0x0B130u, vb, p->vs_user_sgprs < 4u ? p->vs_user_sgprs : 4u);
    }
    {
        uint32_t ud[32];
        memset(ud, 0, sizeof ud);
        uint32_t n = p->ps_user_sgprs;
        if (n > 32u) return set_why(why, why_cap, "PS user SGPR count exceeds 32");
        for (uint32_t i = 0; i < p->ps_tex_count && i < AMDGPU_3D_TEXTURES; i++) {
            const amdgpu_3d_texture_desc_t *td = &desc->texture[i];
            uint32_t base = 12u * i;
            if (base + 12u > n) return set_why(why, why_cap, "PS texture SGPR layout overflow");
            amdgpu_3d_build_img_rsrc(&ud[base], gpu->texture_va[i], td->width, td->height,
                                     td->bgra, desc->tile_mode_index, gen);
            amdgpu_3d_build_sampler_rsrc(&ud[base + 8u], td->linear,
                                         td->address_u, td->address_v, td->border, gen);
        }
        if (n) amdgpu_3d_emit_set_sh(&w, 0x0B030u, ud, n);
    }

    /* 2. Colour target / blend / viewport state (CONTEXT block). */
    {
        uint32_t arr[14];
        memset(arr, 0, sizeof arr);
        uint32_t tile = desc->tile_mode_index & 0x1Fu;
        uint32_t pitch_tile_max = (desc->color_pitch / 32u) - 1u;
        uint64_t slice_tiles = ((uint64_t)desc->color_pitch / 4u) * desc->height / 64u;
        uint32_t slice_tile_max = slice_tiles ? (uint32_t)(slice_tiles - 1u) : 0u;
        arr[0] = (uint32_t)(gpu->color_va >> 8);
        arr[1] = (pitch_tile_max & 0x7FFu) | ((pitch_tile_max & 0x7FFu) << 20);
        arr[2] = slice_tile_max & 0x3FFFFFu;
        arr[3] = 0; /* view */
        arr[4] = (10u << 2) | ((desc->bgra ? 1u : 0u) << 11) |
                 (1u << 15) | (1u << 17); /* 8_8_8_8, swap, blend_clamp, simple_float */
        arr[5] = tile | (tile << 5); /* tile_mode_index, fmask tile mode index */
        for (uint32_t i = 6; i < 13; i++) arr[i] = 0;
        arr[13] = 0; /* DCC_BASE on GFX8 */
        amdgpu_3d_emit_set_context(&w, 0x28C60u, arr, gen >= 3 ? 14u : 13u);
    }
    {
        uint32_t v[2] = { desc->color_mask & 15u, 0xFu };
        amdgpu_3d_emit_set_context(&w, 0x28238u, v, 2); /* CB_TARGET_MASK, CB_SHADER_MASK */
        uint32_t cc = (1u << 4) /* MODE = CB_NORMAL */ | (0xCCu << 16); /* ROP3 copy */
        amdgpu_3d_emit_set_context(&w, 0x28808u, &cc, 1); /* CB_COLOR_CONTROL */
        uint32_t b = 0;
        if (desc->blend) {
            uint32_t sf = 0, df = 0, op = 0, sfa = 0, dfa = 0, opa = 0;
            (void)amdgpu_3d_map_blend_factor(desc->src_blend, &sf);
            (void)amdgpu_3d_map_blend_factor(desc->dst_blend, &df);
            (void)amdgpu_3d_map_blend_op(desc->blend_op, &op);
            (void)amdgpu_3d_map_blend_factor(desc->src_alpha, &sfa);
            (void)amdgpu_3d_map_blend_factor(desc->dst_alpha, &dfa);
            (void)amdgpu_3d_map_blend_op(desc->alpha_op, &opa);
            b = (sf & 0x1Fu) | ((op & 7u) << 5) | ((df & 0x1Fu) << 8) |
                ((sfa & 0x1Fu) << 16) | ((opa & 7u) << 21) | ((dfa & 0x1Fu) << 24) |
                (1u << 29) /* separate alpha */ | (1u << 30) /* enable */;
        }
        amdgpu_3d_emit_set_context(&w, 0x28780u, &b, 1);
        uint32_t zero4[4] = { 0, 0, 0, 0 };
        amdgpu_3d_emit_set_context(&w, 0x28414u, zero4, 4); /* CB_BLEND_RED..ALPHA */
    }

    /* 3. Depth / stencil state. */
    {
        uint32_t zctl = desc->has_depth ? (desc->depth_test ? (1u << 1) : 0u) |
                                         (desc->depth_write ? (1u << 2) : 0u) : 0u;
        uint32_t cmp = 7u;
        if (desc->has_depth) (void)amdgpu_3d_map_compare(desc->depth_func, &cmp);
        if (desc->has_depth) zctl |= (cmp & 7u) << 4;
        uint32_t dv[5] = { 0u, 0u, 0u, 0u, 0u };
        amdgpu_3d_emit_set_context(&w, 0x28000u, dv, 5); /* RENDER_CONTROL..OVERRIDE2 */
        uint32_t d[9];
        memset(d, 0, sizeof d);
        if (desc->has_depth) {
            uint32_t tile = desc->tile_mode_index & 7u;
            uint32_t ptm = (desc->depth_pitch / 32u) - 1u;
            uint32_t htm = ((desc->height + 7u) / 8u) - 1u;
            d[0] = 1u | (1u << 4); /* ADDR5_SWIZZLE_MASK, ARRAY_LINEAR_ALIGNED */
            d[1] = 3u /* Z_32_FLOAT */ | (tile << 20);
            d[2] = 0; /* stencil invalid */
            d[3] = (uint32_t)(gpu->depth_va >> 8);
            d[4] = 0;
            d[5] = (uint32_t)(gpu->depth_va >> 8);
            d[6] = 0;
            d[7] = (ptm & 0x7FFu) | ((htm & 0x7FFu) << 11);
            d[8] = 0;
        }
        amdgpu_3d_emit_set_context(&w, 0x2803Cu, d, 9); /* DEPTH_INFO..DEPTH_SLICE */
        amdgpu_3d_emit_set_context(&w, 0x28800u, &zctl, 1); /* DB_DEPTH_CONTROL */
        uint32_t dsc = 0;
        amdgpu_3d_emit_set_context(&w, 0x2880Cu, &dsc, 1); /* DB_SHADER_CONTROL */
    }

    /* 4. Rasterizer / scissor / viewport. */
    {
        uint32_t m0[2] = { 2u /* VPORT_SCISSOR_ENABLE */, 0u };
        amdgpu_3d_emit_set_context(&w, 0x28A48u, m0, 2); /* PA_SC_MODE_CNTL_0/1 */
        uint32_t sc = 0;
        if (desc->cull == 2u) sc |= 1u;               /* CULL_FRONT */
        if (desc->cull == 3u) sc |= 2u;               /* CULL_BACK */
        if (!desc->front_ccw) sc |= 4u;               /* FACE = CW front */
        sc |= (2u << 5) | (2u << 8);                  /* draw triangles front/back */
        uint32_t clip = (1u << 19) | (1u << 24);      /* DX clip def, linear attr clip */
        uint32_t vte = 0x3Fu | (1u << 8) | (1u << 9) | (1u << 10); /* float XY/Z, W0 fmt */
        uint32_t vsout = 0;
        uint32_t blk[4] = { clip, sc, vte, vsout };
        amdgpu_3d_emit_set_context(&w, 0x28810u, blk, 4);
        uint32_t vtx = 1u | (2u << 1) | (5u << 3);    /* PIX_CENTER, round-even, 16.8 */
        uint32_t zero = 0;
        amdgpu_3d_emit_set_context(&w, 0x28BE4u, &vtx, 1);
        amdgpu_3d_emit_set_context(&w, 0x28234u, &zero, 1);
        float gb[4] = { 4.0f, 1.0f, 4.0f, 1.0f };
        uint32_t gbw[4] = { fbits(gb[0]), fbits(gb[1]), fbits(gb[2]), fbits(gb[3]) };
        amdgpu_3d_emit_set_context(&w, 0x28BE8u, gbw, 4);
        uint32_t sstl[2] = { 0u, 16384u | (16384u << 16) };
        amdgpu_3d_emit_set_context(&w, 0x28030u, sstl, 2); /* SCREEN_SCISSOR */
        uint32_t wst[2] = { (1u << 31), desc->width | (desc->height << 16) };
        amdgpu_3d_emit_set_context(&w, 0x28204u, wst, 2); /* WINDOW_SCISSOR */
        uint32_t gst[2] = { (1u << 31), 16384u | (16384u << 16) };
        amdgpu_3d_emit_set_context(&w, 0x28240u, gst, 2); /* GENERIC_SCISSOR */
        uint32_t vst[2] = {
            (desc->vx & 0x7FFFu) | ((desc->vy & 0x7FFFu) << 16) | (1u << 31),
            ((desc->vx + desc->vw) & 0xFFFFu) | (((desc->vy + desc->vh) & 0xFFFFu) << 16)
        };
        amdgpu_3d_emit_set_context(&w, 0x28250u, vst, 2); /* VPORT_SCISSOR_0 */
        uint32_t vp[6] = {
            fbits((float)desc->vw * 0.5f),
            fbits((float)desc->vx + (float)desc->vw * 0.5f),
            fbits(-(float)desc->vh * 0.5f),
            fbits((float)desc->vy + (float)desc->vh * 0.5f),
            fbits(desc->maxz - desc->minz),
            fbits(desc->minz)
        };
        amdgpu_3d_emit_set_context(&w, 0x2843Cu, vp, 6);
        uint32_t zmm[2] = { fbits(desc->minz), fbits(desc->maxz) };
        amdgpu_3d_emit_set_context(&w, 0x282D0u, zmm, 2);
        uint32_t lc[2] = { 0u, 0u };
        amdgpu_3d_emit_set_context(&w, 0x28BDCu, lc, 1); /* PA_SC_LINE_CNTL */
        amdgpu_3d_emit_set_context(&w, 0x28B78u, lc, 1); /* POLY_OFFSET_DB_FMT */
        uint32_t edge = 0xAu | (0xAu << 4) | (0xAu << 8) | (0x1Au << 12) |
                        (0x26u << 18) | (0xAu << 24) | (0xAu << 28);
        amdgpu_3d_emit_set_context(&w, 0x28230u, &edge, 1);
    }

    /* 5. Vertex/geometry setup and VS/PS SPI configuration. */
    {
        uint32_t prim = desc->strip ? 6u : 4u; /* DI_PT_TRISTRIP / TRILIST */
        if (gen == 1) amdgpu_3d_emit_set_config(&w, AMDGPU_3D_REG_VGT_PRIMITIVE_TYPE_SI, &prim, 1);
        else amdgpu_3d_emit_set_uconfig(&w, AMDGPU_3D_REG_VGT_PRIMITIVE_TYPE_CIK, &prim, 1);
        uint32_t gsm[2] = { 0u, gen >= 2 ? (64u | (4u << 11)) : 0u };
        amdgpu_3d_emit_set_context(&w, 0x28A40u, gsm, gen >= 2 ? 2u : 1u);
        uint32_t gspv[3] = { 128u, 0x40u, 2u }; /* VGT_GS_PER_ES, ES_PER_GS, GS_PER_VS */
        amdgpu_3d_emit_set_context(&w, 0x28A54u, gspv, 3u);
        uint32_t gsout = 2u, multi = 127u, step = 1u;
        amdgpu_3d_emit_set_context(&w, 0x28A6Cu, &gsout, 1);
        amdgpu_3d_emit_set_context(&w, 0x28AA8u, &multi, 1);
        amdgpu_3d_emit_set_context(&w, 0x28AA0u, &step, 1); /* INSTANCE_STEP_RATE_0 */
        uint32_t idxrange[3] = { 0xFFFFFFFFu, 0u, 0u };
        amdgpu_3d_emit_set_context(&w, 0x28400u, idxrange, 3);
        uint32_t reuse[2] = { 14u, 16u };
        amdgpu_3d_emit_set_context(&w, 0x28C58u, reuse, 2);
        uint32_t zero = 0;
        amdgpu_3d_emit_set_context(&w, 0x28A84u, &zero, 1); /* VGT_PRIMITIVEID_EN */
        amdgpu_3d_emit_set_context(&w, 0x28B28u, &zero, 1); /* STREAMOUT OPAQUE OFFSET */
        amdgpu_3d_emit_set_context(&w, 0x28B98u, &zero, 1); /* STREAMOUT BUFFER CFG */
        amdgpu_3d_emit_set_context(&w, 0x28AB8u, &zero, 1); /* VGT_VTX_CNT_EN */
        uint32_t bc[2] = { 0u, 0u };
        amdgpu_3d_emit_set_context(&w, 0x28080u, bc, gen >= 2 ? 2u : 1u); /* TA_BC_BASE */
    }
    {
        uint32_t pina[2] = { 2u, 2u }; /* SPI_PS_INPUT_ENA/ADDR: PERSP_CENTER */
        amdgpu_3d_emit_set_context(&w, 0x286CCu, pina, 2);
        uint32_t interp0 = 1u; /* FLAT_SHADE_ENA */
        amdgpu_3d_emit_set_context(&w, 0x286D4u, &interp0, 1);
        uint32_t psctl = p->ps_num_interp & 0x3Fu;
        amdgpu_3d_emit_set_context(&w, 0x286D8u, &psctl, 1);
        uint32_t bary = 1u << 24; /* FRONT_FACE_ALL_BITS */
        amdgpu_3d_emit_set_context(&w, 0x286E0u, &bary, 1);
        uint32_t vso = ((p->vs_varying_count ? p->vs_varying_count - 1u : 0u) & 0x1Fu) << 1;
        amdgpu_3d_emit_set_context(&w, 0x286C4u, &vso, 1);
        uint32_t fmt[3] = { 4u /* POS0 4COMP */, 0u /* ZERO */, 9u /* 32_ABGR */ };
        amdgpu_3d_emit_set_context(&w, 0x2870Cu, fmt, 3);
        if (p->ps_num_interp) {
            uint32_t cntl[AMDGPU_ISA_MAX_SEMANTICS];
            for (uint32_t i = 0; i < p->ps_num_interp && i < AMDGPU_ISA_MAX_SEMANTICS; i++)
                cntl[i] = p->ps_input_offset[i] & 0x3Fu;
            amdgpu_3d_emit_set_context(&w, 0x28644u,
                                       cntl, p->ps_num_interp < AMDGPU_ISA_MAX_SEMANTICS
                                                 ? p->ps_num_interp : AMDGPU_ISA_MAX_SEMANTICS);
        }
    }

    /* 6. Draw packets. */
    amdgpu_3d_emit_index_type(&w, 0u); /* 16-bit indices */
    amdgpu_3d_emit_num_instances(&w, 1u);
    amdgpu_3d_emit_draw_index_2(&w, desc->nindices, gpu->ibo_va, desc->nindices);
    if (!amdgpu_3d_writer_ok(&w)) return set_why(why, why_cap, "batch buffer overflow");
    *out_nwords = w.n;
    return true;
}

/* ============================================================
 * gpu3d_backend_t runtime front end
 * ============================================================ */
enum { ST_ABSENT = 0, ST_READY = 1, ST_FAULTED = 2 };
static int B_state = ST_ABSENT;
static uint32_t B_completed, B_failed_submits, B_pinned_objects;
static uint32_t B_tile_mode = 0, B_gen;
static bool B_selftest_attempted, B_selftest_passed, B_selftest_active;
static char B_status[192] = "AMD 3D: not initialized";
static char B_selftest_status[192] = "AMD 3D self-test: not run";

static void set_status(const char *fmt, ...) {
    va_list ap; va_start(ap, fmt);
    vsnprintf(B_status, sizeof B_status, fmt, ap);
    va_end(ap);
}
static void set_selftest_status(const char *fmt, ...) {
    va_list ap; va_start(ap, fmt);
    vsnprintf(B_selftest_status, sizeof B_selftest_status, fmt, ap);
    va_end(ap);
}
bool amdgpu_3d_available(void) {
    return B_state == ST_READY && B_selftest_passed && amdgpu_cmd_ready() && !amdgpu_cmd_wedged();
}
bool amdgpu_3d_selftest_passed(void) { return B_selftest_passed; }
const char *amdgpu_3d_status(void) { return B_status; }
const char *amdgpu_3d_selftest_status(void) { return B_selftest_status; }
bool amdgpu_3d_option_enabled(void) { return amdgpu_3d_stage_requested(); }

/* Resident staging objects in VRAM. */
typedef struct { amdgpu_vram_obj_t obj; bool live; } amd_cache_slot_t;
typedef struct {
    amd_cache_slot_t color, depth, vbo, ibo, shader;
    amd_cache_slot_t tex[AMDGPU_3D_TEXTURES];
} amd_cache_t;
static amd_cache_t B_cache;
static uint32_t B_batch[AMDGPU_3D_MAX_BATCH_WORDS];

static void cache_slot_release(amd_cache_slot_t *s) {
    if (s && s->live) amdgpu_vram_free(&s->obj);
    if (s) memset(s, 0, sizeof *s);
}
static uint32_t cache_live_count(void) {
    const amd_cache_slot_t *slots[] = { &B_cache.color, &B_cache.depth, &B_cache.vbo,
                                        &B_cache.ibo, &B_cache.shader };
    uint32_t n = 0;
    for (size_t i = 0; i < ARRAY_LEN(slots); i++) if (slots[i]->live) n++;
    for (uint32_t i = 0; i < AMDGPU_3D_TEXTURES; i++) if (B_cache.tex[i].live) n++;
    return n;
}
static bool cache_ensure(amd_cache_slot_t *s, uint32_t bytes, uint32_t align) {
    if (!s || !bytes) return false;
    if (s->live && s->obj.bytes >= bytes) return true;
    amdgpu_vram_obj_t n;
    memset(&n, 0, sizeof n);
    if (!amdgpu_vram_alloc(&n, bytes, align)) return false;
    if (s->live) amdgpu_vram_free(&s->obj);
    s->obj = n;
    s->live = true;
    return true;
}
static uint32_t cache_pin_all(void) {
    uint32_t n = cache_live_count();
    B_pinned_objects += n;
    memset(&B_cache, 0, sizeof B_cache);
    return n;
}
void amdgpu_3d_diagnostics(char *out, size_t cap) {
    if (!out || !cap) return;
    snprintf(out, cap,
             "AMD 3D: state=%s gen=%u tile_mode=%u completed=%u failed_submits=%u pinned=%u cache_live=%u selftest=%s status=%s\n",
             B_state == ST_READY ? "ready" : (B_state == ST_FAULTED ? "faulted" : "absent"),
             B_gen, B_tile_mode, B_completed, B_failed_submits, B_pinned_objects,
             cache_live_count(),
             B_selftest_attempted ? (B_selftest_passed ? "passed" : "failed") : "not-run",
             B_status);
}

static bool compile_draw_alloc(const gpu3d_draw_t *d, int gen,
                               amdgpu_3d_program_t *prog,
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
        if (amdgpu_3d_compile_program(d, gen, vw, cap, pw, cap, prog,
                                      local_why, sizeof local_why)) {
            *vs_words = vw; *ps_words = pw;
            if (why && why_cap) why[0] = 0;
            return true;
        }
        kfree(vw); kfree(pw);
        if (contains(local_why, "capacity") && cap < AMDGPU_3D_MAX_STAGE_WORDS) {
            cap <<= 1;
            if (cap > AMDGPU_3D_MAX_STAGE_WORDS) cap = AMDGPU_3D_MAX_STAGE_WORDS;
            continue;
        }
        if (why && why_cap) snprintf(why, why_cap, "%s", local_why);
        return false;
    }
}

static bool draw_execute(const gpu3d_draw_t *d) {
    char why[128];
    if (!amdgpu_3d_validate_draw(d, why, sizeof why)) {
        set_status("AMD 3D rejected draw: %s", why);
        return false;
    }
    int gen = amdgpu_generation();
    if (gen < 1 || gen > 4) {
        set_status("AMD 3D rejected draw: unsupported generation");
        return false;
    }
    amdgpu_3d_program_t prog;
    memset(&prog, 0, sizeof prog);
    uint32_t *vs_words = NULL, *ps_words = NULL;
    if (!compile_draw_alloc(d, gen, &prog, &vs_words, &ps_words, why, sizeof why)) {
        set_status("AMD 3D rejected shader: %s", why);
        return false;
    }
    amdgpu_3d_state_desc_t desc;
    amdgpu_3d_desc_from_draw(d, &prog, B_tile_mode, &desc);

    uint64_t color_bytes = (uint64_t)desc.color_pitch * desc.height;
    uint64_t depth_bytes = desc.has_depth ? (uint64_t)desc.depth_pitch * desc.height : 0u;
    uint64_t vbo_bytes = (uint64_t)desc.input_slots * 16u * desc.nvertices;
    uint64_t ibo_bytes = (uint64_t)desc.nindices * 2u;
    uint64_t shader_bytes = prog.shader_buffer_bytes;
    bool ok = color_bytes && color_bytes <= 0x7FFF0000u &&
              vbo_bytes && vbo_bytes <= 0x7FFF0000u &&
              ibo_bytes && ibo_bytes <= 0x7FFF0000u &&
              shader_bytes && shader_bytes <= 0x7FFF0000u &&
              (!desc.has_depth || (depth_bytes && depth_bytes <= 0x7FFF0000u));
    if (ok && !cache_ensure(&B_cache.color, (uint32_t)color_bytes, 4096u)) ok = false;
    if (ok && desc.has_depth && !cache_ensure(&B_cache.depth, (uint32_t)depth_bytes, 4096u)) ok = false;
    if (ok && !cache_ensure(&B_cache.vbo, (uint32_t)vbo_bytes, 4096u)) ok = false;
    if (ok && !cache_ensure(&B_cache.ibo, (uint32_t)ibo_bytes, 4096u)) ok = false;
    if (ok && !cache_ensure(&B_cache.shader, (uint32_t)shader_bytes, 4096u)) ok = false;
    for (uint32_t i = 0; ok && i < desc.ntextures; i++) {
        uint64_t bytes = (uint64_t)desc.texture[i].pitch * desc.texture[i].height;
        if (!bytes || bytes > 0x7FFF0000u || !cache_ensure(&B_cache.tex[i], (uint32_t)bytes, 4096u))
            ok = false;
    }
    if (!ok) {
        kfree(vs_words); kfree(ps_words);
        set_status("AMD 3D staging allocation failed; CPU fallback retained");
        return false;
    }
    if (!amdgpu_3d_pack_shader_code(&prog, vs_words, ps_words,
                                    B_cache.shader.obj.backing, B_cache.shader.obj.bytes)) {
        kfree(vs_words); kfree(ps_words);
        set_status("AMD 3D shader pack failed; CPU fallback retained");
        return false;
    }
    kfree(vs_words); kfree(ps_words);
    vs_words = ps_words = NULL;

    amdgpu_3d_gpu_layout_t layout;
    memset(&layout, 0, sizeof layout);
    layout.color_va = B_cache.color.obj.mc_addr;
    layout.depth_va = desc.has_depth ? B_cache.depth.obj.mc_addr : 0u;
    layout.vbo_va = B_cache.vbo.obj.mc_addr;
    layout.ibo_va = B_cache.ibo.obj.mc_addr;
    layout.shader_va = B_cache.shader.obj.mc_addr;
    for (uint32_t i = 0; i < desc.prog.ps_tex_count && i < AMDGPU_3D_TEXTURES; i++)
        layout.texture_va[i] = B_cache.tex[i].obj.mc_addr;

    for (uint32_t y = 0; y < desc.height; y++) {
        memcpy((uint8_t *)B_cache.color.obj.backing + (size_t)y * desc.color_pitch,
               d->color + (size_t)y * d->color_pitch, (size_t)desc.width * 4u);
        if (desc.has_depth) {
            memcpy((uint8_t *)B_cache.depth.obj.backing + (size_t)y * desc.depth_pitch,
                   (const uint8_t *)d->depth + (size_t)y * d->depth_pitch,
                   (size_t)desc.width * 4u);
        }
    }
    memcpy(B_cache.vbo.obj.backing, d->vertices, (size_t)vbo_bytes);
    memcpy(B_cache.ibo.obj.backing, d->indices, (size_t)ibo_bytes);
    for (uint32_t i = 0; i < desc.ntextures; i++) {
        const gpu3d_texture_t *t = &d->texture[i];
        uint8_t *dst = (uint8_t *)B_cache.tex[i].obj.backing;
        uint32_t tp = desc.texture[i].pitch;
        uint32_t row = t->width * 4u;
        for (uint32_t y = 0; y < t->height; y++) {
            memcpy(dst + (size_t)y * tp, t->data + (size_t)y * t->pitch, row);
            if (tp > row) memset(dst + (size_t)y * tp + row, 0, tp - row);
        }
    }

    uint32_t batch_words = 0;
    if (!amdgpu_3d_build_draw_batch(&desc, &layout, gen, B_batch,
                                    AMDGPU_3D_MAX_BATCH_WORDS, &batch_words,
                                    why, sizeof why)) {
        set_status("AMD 3D batch build failed: %s", why);
        return false;
    }
    __sync_synchronize();
    amdgpu_vram_flush();
    bool submitted = amdgpu_cmd_submit_batch(B_batch, batch_words,
                                             AMDGPU_3D_SUBMIT_TIMEOUT_MS);
    if (!submitted) {
        B_failed_submits++;
        uint32_t pinned = cache_pin_all();
        B_state = ST_FAULTED;
        set_status("AMD 3D submit failed/unconfirmed; %u VRAM objects pinned; CPU fallback retained",
                   pinned);
        return false;
    }
    __sync_synchronize();
    for (uint32_t y = 0; y < desc.height; y++) {
        memcpy(d->color + (size_t)y * d->color_pitch,
               (const uint8_t *)B_cache.color.obj.backing + (size_t)y * desc.color_pitch,
               (size_t)desc.width * 4u);
        if (desc.has_depth) {
            memcpy((uint8_t *)d->depth + (size_t)y * d->depth_pitch,
                   (const uint8_t *)B_cache.depth.obj.backing + (size_t)y * desc.depth_pitch,
                   (size_t)desc.width * 4u);
        }
    }
    __sync_synchronize();
    if (!B_selftest_active) {
        B_completed++;
        set_status("AMD 3D draw OK (completed=%u fence=%08x)", B_completed,
                   amdgpu_cmd_last_fence());
    }
    return true;
}

/* ---------------- deterministic hardware self-test ---------------- */
#define ST_W 16u
#define ST_H 16u
#define ST_PITCH (ST_W * 4u)
#define ST_SENTINEL 0x00112233u
static uint8_t st_color[ST_W * ST_H * 4u];
static float st_depth[ST_W * ST_H];
static float st_vertices[3][4] = {
    { -1.0f, -1.0f, 0.5f, 1.0f },
    {  3.0f, -1.0f, 0.5f, 1.0f },
    { -1.0f,  3.0f, 0.5f, 1.0f }
};
static uint16_t st_indices[3] = { 0, 1, 2 };
static uint32_t st_vs[16], st_ps[16];
static uint32_t st_vs_n, st_ps_n;

static void st_build_shaders(void) {
    static const uint32_t vs[] = {
        0xFFFE0300u,
        0x0200001Fu, 0x80000005u, 0x900F0000u, /* DCL in0 (slot0) */
        0x0200001Fu, 0x80000000u, 0xE00F0000u, /* DCL out0 POSITION */
        0x02000001u, 0xE00F0000u, 0x90E40000u, /* MOV out0, in0 */
        0x0000FFFFu
    };
    static const uint32_t ps[] = {
        0xFFFF0300u,
        0x05000051u, 0xA00F0000u, 0x3E800000u, 0x3F000000u, 0x3F400000u, 0x3F800000u,
        0x02000001u, 0x800F0800u, 0xA0E40000u, /* MOV color0, c0 */
        0x0000FFFFu
    };
    memcpy(st_vs, vs, sizeof vs);
    memcpy(st_ps, ps, sizeof ps);
    st_vs_n = (uint32_t)ARRAY_LEN(vs);
    st_ps_n = (uint32_t)ARRAY_LEN(ps);
}
static bool st_check_color(uint32_t *mismatches, uint32_t *fx, uint32_t *fy, uint32_t *fw) {
    uint32_t bad = 0;
    for (uint32_t y = 0; y < ST_H; y++) {
        const uint32_t *row = (const uint32_t *)(const void *)(st_color + (size_t)y * ST_PITCH);
        for (uint32_t x = 0; x < ST_W; x++) {
            uint32_t w = row[x];
            int r = (int)(w & 0xFFu), g = (int)((w >> 8) & 0xFFu);
            int b = (int)((w >> 16) & 0xFFu), a = (int)((w >> 24) & 0xFFu);
            if (r < 62 || r > 66 || g < 126 || g > 130 || b < 190 || b > 194 || a < 253) {
                if (!bad) { *fx = x; *fy = y; *fw = w; }
                bad++;
            }
        }
    }
    *mismatches = bad;
    return bad == 0;
}
static bool st_check_depth(uint32_t *mismatches, uint32_t *fx, uint32_t *fy, float *fv) {
    uint32_t bad = 0;
    for (uint32_t y = 0; y < ST_H; y++) {
        const float *row = (const float *)(const void *)((const uint8_t *)st_depth + y * ST_PITCH);
        for (uint32_t x = 0; x < ST_W; x++) {
            float v = row[x];
            if (!(v >= 0.49f && v <= 0.51f)) {
                if (!bad) { *fx = x; *fy = y; *fv = v; }
                bad++;
            }
        }
    }
    *mismatches = bad;
    return bad == 0;
}
static void st_fill_sentinel(void) {
    for (uint32_t i = 0; i < ST_W * ST_H; i++) {
        ((uint32_t *)(void *)st_color)[i] = ST_SENTINEL;
        st_depth[i] = 1.0f;
    }
}
static void st_make_draw(gpu3d_draw_t *d, bool depth) {
    memset(d, 0, sizeof *d);
    st_build_shaders();
    d->width = ST_W; d->height = ST_H;
    d->color_pitch = ST_PITCH;
    d->depth_pitch = depth ? ST_PITCH : 0u;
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
    d->vx = 0; d->vy = 0; d->vw = ST_W; d->vh = ST_H;
    d->minz = 0.0f; d->maxz = 1.0f;
    d->depth_test = depth; d->depth_write = depth;
    d->front_ccw = true;
    d->depth_func = 2; /* D3D LESS */
    d->cull = 1;       /* none */
    d->color_mask = 15;
    d->blend = false;
    d->src_blend = 2; d->dst_blend = 1; d->blend_op = 1;
    d->src_alpha = 2; d->dst_alpha = 1; d->alpha_op = 1;
    d->vs.words = st_vs; d->vs.nwords = st_vs_n; d->vs.serial = 1;
    d->ps.words = st_ps; d->ps.nwords = st_ps_n; d->ps.serial = 1;
}
static bool selftest_run(void) {
    if (B_selftest_active) return false;
    B_selftest_attempted = true;
    B_selftest_passed = false;
    B_selftest_active = true;
    char fail[160] = "";
    bool ok = true;
    gpu3d_draw_t d;
    st_fill_sentinel();
    st_make_draw(&d, false);
    if (!draw_execute(&d)) {
        snprintf(fail, sizeof fail, "colour draw failed (%s)", B_status);
        ok = false;
    } else {
        uint32_t bad, fx = 0, fy = 0, fw = 0;
        if (!st_check_color(&bad, &fx, &fy, &fw)) {
            snprintf(fail, sizeof fail, "colour mismatch at (%u,%u): got %08x, %u/%u wrong",
                     fx, fy, fw, bad, ST_W * ST_H);
            ok = false;
        }
    }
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
                snprintf(fail, sizeof fail, "depth-draw colour mismatch at (%u,%u): got %08x",
                         cfx, cfy, cfw);
                ok = false;
            } else if (!st_check_depth(&bad, &fx, &fy, &fv)) {
                snprintf(fail, sizeof fail, "depth mismatch at (%u,%u): got %.4f, %u/%u wrong",
                         fx, fy, fv, bad, ST_W * ST_H);
                ok = false;
            }
        }
    }
    B_selftest_active = false;
    B_selftest_passed = ok;
    if (ok) {
        set_selftest_status("AMD 3D self-test PASSED: colour + depth (%ux%u), fence=%08x",
                            ST_W, ST_H, amdgpu_cmd_last_fence());
    } else {
        set_selftest_status("AMD 3D self-test FAILED: %s", fail[0] ? fail : "unknown failure");
        set_status("%s", B_selftest_status);
    }
    return ok;
}

bool amdgpu_3d_init(void) {
    if (B_state == ST_READY && B_selftest_passed) return true;
    if (!amdgpu_available()) {
        B_state = ST_ABSENT;
        set_status("AMD 3D unavailable: AMD probe not active");
        return false;
    }
    if (!amdgpu_3d_option_enabled()) {
        B_state = ST_ABSENT;
        set_status("AMD 3D unavailable: boot with amdgpu=3d (CPU fallback active)");
        return false;
    }
    int gen = amdgpu_generation();
    int dce = amdgpu_dce_version();
    if (gen < 1 || gen > 4 || dce == 12 || dce > 11) {
        B_state = ST_ABSENT;
        set_status("AMD 3D unavailable: GCN%d/DCE%d not in validated GCN1..4 DCE6..11 scope",
                   gen, dce);
        return false;
    }
    B_gen = (uint32_t)gen;
    if (!amdgpu_mem_ready()) {
        set_status("AMD 3D unavailable: VRAM stage not ready");
        B_state = ST_ABSENT;
        return false;
    }
    if (!amdgpu_cmd_ready() || amdgpu_cmd_wedged()) {
        set_status("AMD 3D unavailable: GFX ring not ready/wedged; CPU fallback retained");
        B_state = ST_ABSENT;
        return false;
    }
    if (!B_selftest_passed) {
        uint32_t modes[32];
        for (uint32_t i = 0; i < 32u; i++)
            modes[i] = amdgpu_mmio_read(AMDGPU_3D_REG_GB_TILE_MODE0 + i * 4u);
        if (!amdgpu_3d_scan_linear_tile_mode(modes, &B_tile_mode)) {
            set_status("AMD 3D unavailable: no linear-aligned GB_TILE_MODE entry");
            B_state = ST_ABSENT;
            B_selftest_attempted = true;
            B_selftest_passed = false;
            set_selftest_status("AMD 3D self-test not run: no linear GB_TILE_MODE entry");
            return false;
        }
    }
    if (B_state == ST_READY && B_selftest_passed) return true;
    if (B_selftest_passed) {
        if (!amdgpu_cmd_ready() || amdgpu_cmd_wedged()) return false;
        B_state = ST_READY;
        set_status("AMD GCN%u 3D ready (self-test passed; physical validation pending)", B_gen);
        return true;
    }
    bool ok = selftest_run();
    klog("amdgpu: %s", B_selftest_status);
    if (!ok) {
        B_state = ST_ABSENT;
        set_status("AMD GCN%u 3D unavailable: %s; CPU fallback retained",
                   B_gen, B_selftest_status);
        return false;
    }
    B_state = ST_READY;
    set_status("AMD GCN%u 3D ready: self-test passed (SM3 subset + 2D textures; tile_mode=%u; physical validation pending)",
               B_gen, B_tile_mode);
    return true;
}
static bool amd_available(void) { return amdgpu_3d_available(); }
static bool amd_float_depth(void) { return amdgpu_3d_available(); }
static uint32_t amd_completed(void) { return B_completed; }
static bool amd_draw(const gpu3d_draw_t *d) {
    if (!amdgpu_3d_available()) return false;
    return draw_execute(d);
}
const gpu3d_backend_t gpu3d_amd_backend = {
    "AMD GCN GPU",
    amdgpu_3d_init,
    amd_available,
    amd_float_depth,
    amd_completed,
    amd_draw
};
