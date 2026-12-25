/* AMD GCN1..GCN4 (GFX6/7/8) 3D state encoder and minimal gpu3d_backend_t
 * front end for WRLD fixed-function/SM3 draws.
 *
 * Register addresses below are byte offsets into BAR5/the GC register space
 * (the same numbering as the public gfx6/7/8 register database).  PM4
 * SET_*_REG packets carry the dword offset relative to their register block
 * base (CONFIG 0x8000, SH 0xB000, CONTEXT 0x28000, UCONFIG 0x30000).
 *
 * All state/packet builders are pure and host-testable.  The runtime front
 * end only enables the backend after a real GPU self-test succeeds; physical
 * AMD GCN hardware validation is still outstanding. */
#ifndef AMDGPU_3D_BACKEND_H
#define AMDGPU_3D_BACKEND_H
#include "types.h"
#include "gpu3d.h"
#include "amdgpu_3d_isa.h"

#define AMDGPU_3D_MAX_DIM            2048u
#define AMDGPU_3D_MAX_INPUT_SLOTS    16u
#define AMDGPU_3D_MAX_VERTICES       65536u
#define AMDGPU_3D_MAX_INDICES        196608u
#define AMDGPU_3D_MAX_BATCH_WORDS    2048u
#define AMDGPU_3D_MAX_STAGE_WORDS    16384u
#define AMDGPU_3D_SUBMIT_TIMEOUT_MS  2000u
#define AMDGPU_3D_TEXTURES           AMDGPU_ISA_MAX_PS_TEXTURES

/* Register block bases (byte offsets). */
#define AMDGPU_3D_CFG_REG_BASE   0x08000u
#define AMDGPU_3D_SH_REG_BASE    0x0B000u
#define AMDGPU_3D_CTX_REG_BASE   0x28000u
#define AMDGPU_3D_UCFG_REG_BASE  0x30000u

/* Key register byte offsets (GFX6..GFX8). */
#define AMDGPU_3D_REG_VGT_PRIMITIVE_TYPE_SI  0x08958u
#define AMDGPU_3D_REG_VGT_PRIMITIVE_TYPE_CIK 0x30908u
#define AMDGPU_3D_REG_GB_TILE_MODE0          0x09910u
#define AMDGPU_3D_REG_PA_SC_RASTER_CONFIG    0x28350u

/* Compiled VS+PS program metadata. */
typedef struct {
    uint32_t vs_nwords, ps_nwords;
    uint32_t vs_bytes, ps_bytes;
    uint32_t vs_padded_bytes, ps_padded_bytes;
    uint32_t ps_offset_bytes;
    uint32_t shader_buffer_bytes;
    amdgpu_isa_meta_t vs_meta, ps_meta;
    uint32_t vs_user_sgprs, ps_user_sgprs;
    uint32_t vs_tex_count, ps_tex_count;   /* max sampler index + 1 */
    uint32_t vs_varying_count, ps_varying_count;
    uint32_t ps_num_interp;
    uint8_t  ps_input_offset[AMDGPU_ISA_MAX_SEMANTICS]; /* SPI_PS_INPUT_CNTL */
    uint8_t  vs_varying_semantics[AMDGPU_ISA_MAX_SEMANTICS];
    uint8_t  ps_varying_semantics[AMDGPU_ISA_MAX_SEMANTICS];
} amdgpu_3d_program_t;

typedef struct {
    uint32_t width, height, pitch; /* staging pitch (256B aligned) */
    uint32_t address_u, address_v;
    uint32_t border;               /* D3DCOLOR A<<24|R<<16|G<<8|B */
    bool linear, bgra;
} amdgpu_3d_texture_desc_t;

typedef struct {
    uint32_t width, height;
    uint32_t color_pitch, depth_pitch; /* staging pitch, 256B aligned */
    uint32_t vx, vy, vw, vh;
    float minz, maxz;
    bool has_depth;
    bool depth_test, depth_write;
    bool bgra, blend, strip, front_ccw;
    uint32_t depth_func, cull, color_mask;
    uint32_t src_blend, dst_blend, blend_op, src_alpha, dst_alpha, alpha_op;
    uint32_t input_slots, nvertices, nindices;
    uint32_t ntextures;
    amdgpu_3d_texture_desc_t texture[AMDGPU_3D_TEXTURES];
    uint32_t tile_mode_index;      /* linear-aligned GB_TILE_MODE index */
    amdgpu_3d_program_t prog;
} amdgpu_3d_state_desc_t;

typedef struct {
    uint64_t color_va;
    uint64_t depth_va;
    uint64_t vbo_va;
    uint64_t ibo_va;
    uint64_t shader_va;
    uint64_t texture_va[AMDGPU_3D_TEXTURES];
} amdgpu_3d_gpu_layout_t;

typedef struct {
    uint32_t *words;
    uint32_t cap, n;
    bool error;
} amdgpu_3d_writer_t;

/* ---- helpers / validation / compilation ---- */
uint32_t amdgpu_3d_align256(uint32_t v);
uint32_t amdgpu_3d_staging_pitch(uint32_t width); /* align256(width*4) */
bool amdgpu_3d_scan_linear_tile_mode(const uint32_t modes[32], uint32_t *index);
bool amdgpu_3d_validate_draw(const gpu3d_draw_t *d, char *why, size_t why_cap);
bool amdgpu_3d_compile_program(const gpu3d_draw_t *d, int gen,
                               uint32_t *vs_words, uint32_t vs_cap_words,
                               uint32_t *ps_words, uint32_t ps_cap_words,
                               amdgpu_3d_program_t *prog,
                               char *why, size_t why_cap);
bool amdgpu_3d_pack_shader_code(const amdgpu_3d_program_t *prog,
                                const uint32_t *vs_words, const uint32_t *ps_words,
                                void *dst, uint32_t dst_bytes);
void amdgpu_3d_desc_from_draw(const gpu3d_draw_t *d, const amdgpu_3d_program_t *prog,
                              uint32_t tile_mode_index,
                              amdgpu_3d_state_desc_t *desc);

/* ---- D3D -> GCN maps ---- */
bool amdgpu_3d_map_compare(uint32_t d3d_compare, uint32_t *gcn_compare);
bool amdgpu_3d_map_blend_factor(uint32_t d3d_factor, uint32_t *gcn_factor);
bool amdgpu_3d_map_blend_op(uint32_t d3d_op, uint32_t *gcn_op);
bool amdgpu_3d_map_address(uint32_t d3d_address, uint32_t *gcn_clamp);
bool amdgpu_3d_border_type(uint32_t packed_argb, uint32_t *gcn_border_type);

/* ---- pure resource / shader register builders ---- */
void amdgpu_3d_build_vbuf_rsrc(uint32_t out[4], uint64_t va,
                               uint32_t stride, uint32_t num_records);
void amdgpu_3d_build_img_rsrc(uint32_t out[8], uint64_t va,
                              uint32_t width, uint32_t height, bool bgra,
                              uint32_t tile_mode_index, int gen);
void amdgpu_3d_build_sampler_rsrc(uint32_t out[4], bool linear,
                                  uint32_t address_u, uint32_t address_v,
                                  uint32_t border, int gen);
uint32_t amdgpu_3d_shader_rsrc1(const amdgpu_isa_meta_t *m, bool pixel, int gen);
uint32_t amdgpu_3d_shader_rsrc2(const amdgpu_isa_meta_t *m, bool pixel);

/* ---- packet writer ---- */
void amdgpu_3d_writer_init(amdgpu_3d_writer_t *w, uint32_t *words, uint32_t cap_words);
bool amdgpu_3d_writer_ok(const amdgpu_3d_writer_t *w);
void amdgpu_3d_emit_set_context(amdgpu_3d_writer_t *w, uint32_t reg_byte,
                                const uint32_t *vals, uint32_t n);
void amdgpu_3d_emit_set_sh(amdgpu_3d_writer_t *w, uint32_t reg_byte,
                           const uint32_t *vals, uint32_t n);
void amdgpu_3d_emit_set_config(amdgpu_3d_writer_t *w, uint32_t reg_byte,
                               const uint32_t *vals, uint32_t n);
void amdgpu_3d_emit_set_uconfig(amdgpu_3d_writer_t *w, uint32_t reg_byte,
                                const uint32_t *vals, uint32_t n);
void amdgpu_3d_emit_context_control(amdgpu_3d_writer_t *w);
void amdgpu_3d_emit_index_type(amdgpu_3d_writer_t *w, uint32_t index_type);
void amdgpu_3d_emit_num_instances(amdgpu_3d_writer_t *w, uint32_t instances);
void amdgpu_3d_emit_draw_index_2(amdgpu_3d_writer_t *w, uint32_t index_max,
                                 uint64_t index_va, uint32_t count);

/* ---- full draw batch ---- */
bool amdgpu_3d_build_draw_batch(const amdgpu_3d_state_desc_t *desc,
                                const amdgpu_3d_gpu_layout_t *gpu,
                                int gen, uint32_t *batch,
                                uint32_t batch_cap_words,
                                uint32_t *out_nwords,
                                char *why, size_t why_cap);

/* ---- runtime front end / gpu3d_backend_t ---- */
bool amdgpu_3d_init(void);
bool amdgpu_3d_available(void);
bool amdgpu_3d_option_enabled(void);
bool amdgpu_3d_selftest_passed(void);
const char *amdgpu_3d_status(void);
const char *amdgpu_3d_selftest_status(void);
void amdgpu_3d_diagnostics(char *out, size_t cap);
extern const gpu3d_backend_t gpu3d_amd_backend;

#endif
