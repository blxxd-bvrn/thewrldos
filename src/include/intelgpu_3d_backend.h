/* Intel Gen9 (Skylake/Kaby/Coffee/Comet Lake) RCS 3D state encoder and minimal
 * gpu3d_backend_t front end for WRLD fixed-function / SM3 draws, including
 * 2D RGBA8/BGRA8 textures with nearest/linear filtering, D3D addressing
 * (including OGL-mode border-colour samplers) and SM3 TEX/TEXL.
 *
 * The packet and memory-structure layouts below follow the public Gen9
 * (Skylake) command reference / Mesa gen9.xml layouts:
 *   - command headers carry DWord Length = total_dwords - 2 (except the
 *     single-dword PIPELINE_SELECT 0x69040300);
 *   - "offset" fields store a 64- or 32-byte aligned byte offset relative to
 *     the base address named in the packet;
 *   - absolute GPU addresses are 32-bit GGTT VAs from intelgpu_gtt_alloc;
 *   - MOCS fields use the 7-bit MEMORY_OBJECT_CONTROL_STATE encoding
 *     (Index-to-MOCS-Tables in bits 6:1, i.e. index << 1).  The backend uses
 *     the Gen9 i915 write-back table index 2 (0x3B), which the persistent
 *     RCS context programs through the canonical page-1 MOCS/L3CC LRIs.
 *
 * All builders are pure functions with explicit capacities so they can be
 * exercised on the host without a GPU or a kernel runtime. */
#ifndef INTELGPU_3D_BACKEND_H
#define INTELGPU_3D_BACKEND_H
#include "types.h"
#include "gpu3d.h"
#include "intelgpu_3d_eu.h"

/* ---- limits / geometry -------------------------------------------------- */
#define INTELGPU_3D_MAX_DIM            2048u
#define INTELGPU_3D_MAX_INPUT_SLOTS    16u
#define INTELGPU_3D_MAX_VERTICES       65536u
#define INTELGPU_3D_MAX_INDICES        196608u
#define INTELGPU_3D_MAX_SEMANTICS      16u
#define INTELGPU_3D_MAX_STAGE_WORDS    16384u
#define INTELGPU_3D_MAX_BATCH_WORDS    1024u
#define INTELGPU_3D_SUBMIT_TIMEOUT_MS  2000u

/* ---- MOCS --------------------------------------------------------------- */
#define INTELGPU_3D_MOCS_WB_INDEX      2u
#define INTELGPU_3D_MOCS_FIELD(index)  ((uint32_t)(((uint32_t)(index) & 0x3Fu) << 1))

/* ---- Gen9 surface formats ----------------------------------------------- */
#define INTELGPU_3D_FMT_R32G32B32A32_FLOAT 0u
#define INTELGPU_3D_FMT_B8G8R8A8_UNORM     192u
#define INTELGPU_3D_FMT_R8G8B8A8_UNORM     199u
#define INTELGPU_3D_FMT_R32_FLOAT          216u

/* ---- Gen9 command headers ----------------------------------------------- */
#define INTELGPU_3D_CMD_PIPE_CONTROL           0x7A000004u
#define INTELGPU_3D_CMD_PIPELINE_SELECT        0x69040300u
#define INTELGPU_3D_CMD_STATE_BASE_ADDRESS     0x61010011u
#define INTELGPU_3D_CMD_3DSTATE_URB_VS         0x78300000u
#define INTELGPU_3D_CMD_3DSTATE_URB_HS         0x78310000u
#define INTELGPU_3D_CMD_3DSTATE_URB_DS         0x78320000u
#define INTELGPU_3D_CMD_3DSTATE_URB_GS         0x78330000u
#define INTELGPU_3D_CMD_3DSTATE_VF             0x780C0000u
#define INTELGPU_3D_CMD_3DSTATE_VF_TOPOLOGY    0x784B0000u
#define INTELGPU_3D_CMD_3DSTATE_VF_INSTANCING  0x78490001u
#define INTELGPU_3D_CMD_3DSTATE_VF_SGVS        0x784A0000u
#define INTELGPU_3D_CMD_3DSTATE_VERTEX_BUFFERS 0x78080000u
#define INTELGPU_3D_CMD_3DSTATE_VERTEX_ELEMENTS 0x78090000u
#define INTELGPU_3D_CMD_3DSTATE_INDEX_BUFFER   0x780A0003u
#define INTELGPU_3D_CMD_3DSTATE_VS             0x78100007u
#define INTELGPU_3D_CMD_3DSTATE_PS             0x7820000Au
#define INTELGPU_3D_CMD_3DSTATE_PS_EXTRA       0x784F0000u
#define INTELGPU_3D_CMD_3DSTATE_PS_BLEND       0x784D0000u
#define INTELGPU_3D_CMD_3DSTATE_WM             0x78140000u
#define INTELGPU_3D_CMD_3DSTATE_SF             0x78130002u
#define INTELGPU_3D_CMD_3DSTATE_CLIP           0x78120002u
#define INTELGPU_3D_CMD_3DSTATE_SBE            0x781F0004u
#define INTELGPU_3D_CMD_3DSTATE_SBE_SWIZ       0x78510009u
#define INTELGPU_3D_CMD_3DSTATE_RASTER         0x78500003u
#define INTELGPU_3D_CMD_3DSTATE_MULTISAMPLE    0x780D0000u
#define INTELGPU_3D_CMD_3DSTATE_SAMPLE_MASK    0x78180000u
#define INTELGPU_3D_CMD_3DSTATE_DEPTH_BUFFER   0x78050006u
#define INTELGPU_3D_CMD_3DSTATE_STENCIL_BUFFER 0x78060003u
#define INTELGPU_3D_CMD_3DSTATE_WM_DEPTH_STENCIL 0x784E0002u
#define INTELGPU_3D_CMD_3DSTATE_DRAWING_RECTANGLE 0x79000002u
#define INTELGPU_3D_CMD_3DSTATE_VIEWPORT_PTR_SF_CLIP 0x78210000u
#define INTELGPU_3D_CMD_3DSTATE_VIEWPORT_PTR_CC 0x78230000u
#define INTELGPU_3D_CMD_3DSTATE_SCISSOR_PTR    0x780F0000u
#define INTELGPU_3D_CMD_3DSTATE_CC_STATE_PTR   0x780E0000u
#define INTELGPU_3D_CMD_3DSTATE_BLEND_STATE_PTR 0x78240000u
#define INTELGPU_3D_CMD_3DSTATE_SAMPLER_PTR_PS 0x782F0000u
#define INTELGPU_3D_CMD_3DSTATE_BT_PTR_PS      0x782A0000u
#define INTELGPU_3D_CMD_3DSTATE_BT_PTR_VS      0x78260000u
#define INTELGPU_3D_CMD_3DSTATE_CONSTANT_VS    0x78150009u
#define INTELGPU_3D_CMD_3DSTATE_CONSTANT_PS    0x78170009u
#define INTELGPU_3D_CMD_3DPRIMITIVE            0x7B000005u

#define INTELGPU_3D_CMD_3DPRIM_TRILIST        4u
#define INTELGPU_3D_CMD_3DPRIM_TRISTRIP       5u
#define INTELGPU_3D_CMD_SURFTYPE_2D           1u
#define INTELGPU_3D_CMD_SURFTYPE_NULL         7u
#define INTELGPU_3D_CMD_DEPTH_FMT_D32_FLOAT   1u
#define INTELGPU_3D_CMD_INDEX_WORD           1u
#define INTELGPU_3D_VFCOMP_STORE_SRC          1u

/* ---- Gen9 compare / blend enumerations ---------------------------------- */
#define INTELGPU_3D_CMP_ALWAYS       0u
#define INTELGPU_3D_CMP_NEVER        1u
#define INTELGPU_3D_CMP_LESS         2u
#define INTELGPU_3D_CMP_EQUAL        3u
#define INTELGPU_3D_CMP_LEQUAL       4u
#define INTELGPU_3D_CMP_GREATER      5u
#define INTELGPU_3D_CMP_NOTEQUAL     6u
#define INTELGPU_3D_CMP_GEQUAL       7u

#define INTELGPU_3D_BLENDFACTOR_ONE             1u
#define INTELGPU_3D_BLENDFACTOR_SRC_COLOR       2u
#define INTELGPU_3D_BLENDFACTOR_SRC_ALPHA       3u
#define INTELGPU_3D_BLENDFACTOR_DST_ALPHA       4u
#define INTELGPU_3D_BLENDFACTOR_DST_COLOR       5u
#define INTELGPU_3D_BLENDFACTOR_SRC_ALPHA_SAT   6u
#define INTELGPU_3D_BLENDFACTOR_CONST_COLOR     7u
#define INTELGPU_3D_BLENDFACTOR_CONST_ALPHA     8u
#define INTELGPU_3D_BLENDFACTOR_SRC1_COLOR      9u
#define INTELGPU_3D_BLENDFACTOR_SRC1_ALPHA      10u
#define INTELGPU_3D_BLENDFACTOR_ZERO            17u
#define INTELGPU_3D_BLENDFACTOR_INV_SRC_COLOR   18u
#define INTELGPU_3D_BLENDFACTOR_INV_SRC_ALPHA   19u
#define INTELGPU_3D_BLENDFACTOR_INV_DST_ALPHA   20u
#define INTELGPU_3D_BLENDFACTOR_INV_DST_COLOR   21u
#define INTELGPU_3D_BLENDFACTOR_INV_CONST_COLOR 23u
#define INTELGPU_3D_BLENDFACTOR_INV_CONST_ALPHA 24u
#define INTELGPU_3D_BLENDFACTOR_INV_SRC1_COLOR  25u
#define INTELGPU_3D_BLENDFACTOR_INV_SRC1_ALPHA  26u

#define INTELGPU_3D_BLENDOP_ADD       0u
#define INTELGPU_3D_BLENDOP_SUBTRACT  1u
#define INTELGPU_3D_BLENDOP_REVSUB    2u
#define INTELGPU_3D_BLENDOP_MIN       3u
#define INTELGPU_3D_BLENDOP_MAX       4u

/* ---- state / dynamic memory layout (offsets from state base) ------------ */
#define INTELGPU_3D_RT_SURFACE_OFFSET      0u    /* 64B RENDER_SURFACE_STATE */
#define INTELGPU_3D_PS_BINDING_TABLE_OFFSET 64u  /* 64B binding table (16 entries) */
#define INTELGPU_3D_VS_BINDING_TABLE_OFFSET 128u /* 64B empty binding table */
#define INTELGPU_3D_SAMPLER_OFFSET         192u  /* 8 * 16B SAMPLER_STATE */
#define INTELGPU_3D_BLEND_OFFSET           320u  /* 64B BLEND_STATE (3 dwords) */
#define INTELGPU_3D_CC_OFFSET              384u  /* 64B COLOR_CALC_STATE (6 dwords) */
#define INTELGPU_3D_SF_VIEWPORT_OFFSET     448u  /* 64B SF_CLIP_VIEWPORT */
#define INTELGPU_3D_SCISSOR_OFFSET         512u  /* 64B SCISSOR_RECT */
#define INTELGPU_3D_CC_VIEWPORT_OFFSET     576u  /* 64B CC_VIEWPORT */
#define INTELGPU_3D_TEX_SURFACE_OFFSET     640u  /* 8 * 64B texture RENDER_SURFACE_STATE */
#define INTELGPU_3D_BORDER_COLOR_OFFSET    1152u /* 8 * 64B SAMPLER_BORDER_COLOR_STATE slots */
#define INTELGPU_3D_STATE_TOTAL_BYTES      1664u

/* ---- PIPE_CONTROL flag words (second dword; packet bits 32..63) --------- */
#define INTELGPU_3D_PIPE_DEPTH_FLUSH       (1u << 0)
#define INTELGPU_3D_PIPE_STATE_INV         (1u << 2)
#define INTELGPU_3D_PIPE_CONST_INV         (1u << 3)
#define INTELGPU_3D_PIPE_VF_INV            (1u << 4)
#define INTELGPU_3D_PIPE_DC_FLUSH          (1u << 5)
#define INTELGPU_3D_PIPE_CONTROL_FLUSH     (1u << 7)
#define INTELGPU_3D_PIPE_TEX_INV           (1u << 10)
#define INTELGPU_3D_PIPE_INST_INV          (1u << 11)
#define INTELGPU_3D_PIPE_RT_FLUSH          (1u << 12)
#define INTELGPU_3D_PIPE_CS_STALL          (1u << 20)
#define INTELGPU_3D_PIPE_FLUSH_INVALIDATE  (INTELGPU_3D_PIPE_DEPTH_FLUSH | \
    INTELGPU_3D_PIPE_STATE_INV | INTELGPU_3D_PIPE_CONST_INV | \
    INTELGPU_3D_PIPE_VF_INV | INTELGPU_3D_PIPE_DC_FLUSH | \
    INTELGPU_3D_PIPE_CONTROL_FLUSH | INTELGPU_3D_PIPE_TEX_INV | \
    INTELGPU_3D_PIPE_INST_INV | INTELGPU_3D_PIPE_RT_FLUSH | \
    INTELGPU_3D_PIPE_CS_STALL)
#define INTELGPU_3D_PIPE_FLUSH_DRAW_END    (INTELGPU_3D_PIPE_DEPTH_FLUSH | \
    INTELGPU_3D_PIPE_DC_FLUSH | INTELGPU_3D_PIPE_CONTROL_FLUSH | \
    INTELGPU_3D_PIPE_RT_FLUSH | INTELGPU_3D_PIPE_CS_STALL)

/* ---- compiled program metadata ------------------------------------------ */
typedef struct {
    uint32_t vs_kernel_offset;     /* bytes from InstructionBaseAddress, 64B aligned */
    uint32_t ps_kernel_offset;     /* bytes from InstructionBaseAddress, 64B aligned */
    uint32_t vs_nwords, ps_nwords; /* compiled instruction stream dwords */
    uint32_t vs_bytes, ps_bytes;   /* nwords * 4 */
    uint32_t vs_padded_bytes;      /* round up to 64B */
    uint32_t ps_padded_bytes;      /* round up to 64B */
    uint32_t shader_buffer_bytes;  /* ps_kernel_offset + ps_padded_bytes */
    intelgpu_eu_meta_t vs_meta, ps_meta;
    uint32_t vs_constants_supplied, ps_constants_supplied;
    uint32_t vs_constant_rows, ps_constant_rows;
    uint32_t vs_input_slots;       /* highest referenced VS input + 1, 0 = none */
    uint32_t vs_declared_inputs;
    uint32_t vs_varying_count;
    uint8_t  vs_varying_semantics[INTELGPU_3D_MAX_SEMANTICS]; /* ascending */
    uint32_t ps_varying_count;
    uint8_t  ps_varying_semantics[INTELGPU_3D_MAX_SEMANTICS]; /* ascending */
    uint8_t  ps_semantic_vs_slot[INTELGPU_3D_MAX_SEMANTICS]; /* VS varying index per PS slot */
    uint32_t ps_sbe_max_source;    /* highest VS varying slot consumed by PS */
    uint32_t vs_sbe_read_offset;   /* VUE slots skipped (header + position) */
    uint32_t vs_sbe_read_length;   /* 32B units */
    uint32_t ps_sbe_read_length;   /* 32B units */
    uint32_t ps_sampler_count;     /* distinct PS sampler slots used */
    uint32_t ps_sampler_max;       /* highest PS sampler slot + 1 (0 = none) */
    bool has_varyings;
} intelgpu_3d_program_t;

/* ---- draw state description and GPU addresses --------------------------- */
typedef struct {
    uint32_t width, height;
    uint32_t pitch;                /* staging linear pitch, padded to 64B */
    uint32_t format;               /* Gen9 surface format (BGRA8/RGBA8) */
    uint32_t address_u, address_v; /* D3D texture addressing 1..5 (4 = BORDER) */
    uint32_t border;               /* packed ARGB border colour (A<<24|R<<16|G<<8|B) */
    bool linear;                   /* true = bilinear, false = nearest */
    bool bgra;
} intelgpu_3d_texture_desc_t;

typedef struct {
    uint32_t width, height;
    uint32_t color_pitch, depth_pitch; /* staging row pitch, padded to 64B */
    uint32_t vx, vy, vw, vh;
    float minz, maxz;
    bool has_depth;
    bool depth_test, depth_write;  /* effective enables (ANDed with has_depth) */
    bool bgra;
    bool blend;
    bool strip;
    bool front_ccw;
    uint32_t depth_func;           /* D3D compare 0..8 (0/8 = ALWAYS) */
    uint32_t cull;                 /* 1 none, 2 front, 3 back (SVGA/Gen9) */
    uint32_t color_mask;           /* bit0 R, bit1 G, bit2 B, bit3 A */
    uint32_t src_blend, dst_blend, blend_op, src_alpha, dst_alpha, alpha_op;
    uint32_t input_slots, nvertices, nindices;
    uint32_t ntextures;
    intelgpu_3d_texture_desc_t texture[GPU3D_MAX_TEXTURES];
    intelgpu_3d_program_t prog;
} intelgpu_3d_state_desc_t;

typedef struct {
    uint32_t color_va;
    uint32_t depth_va;             /* 0 when !has_depth */
    uint32_t vbo_va;
    uint32_t ibo_va;
    uint32_t state_va;             /* SurfaceStateBaseAddress & DynamicStateBaseAddress */
    uint32_t instr_va;             /* InstructionBaseAddress */
    uint32_t state_pages;          /* 4KB units, >= 1 */
    uint32_t instr_pages;          /* 4KB units, >= 1 */
    uint32_t texture_va[GPU3D_MAX_TEXTURES];
} intelgpu_3d_gpu_layout_t;

/* ---- packet writer ------------------------------------------------------ */
typedef struct {
    uint32_t *words;
    uint32_t cap;                  /* words */
    uint32_t n;                    /* words emitted */
    bool error;                    /* overflow */
} intelgpu_3d_writer_t;

void intelgpu_3d_writer_init(intelgpu_3d_writer_t *w, uint32_t *words, uint32_t cap_words);
bool intelgpu_3d_writer_ok(const intelgpu_3d_writer_t *w);

/* ---- memory structures (exact Gen9 dword layouts) ----------------------- */
typedef struct { uint32_t dw[16]; } intelgpu_3d_render_surface_state_t; /* 64B */
typedef struct { uint32_t dw[1]; }  intelgpu_3d_binding_table_state_t;  /* 4B */
typedef struct { uint32_t dw[4]; }  intelgpu_3d_sampler_state_t;        /* 16B */
typedef struct { uint32_t dw[4]; }  intelgpu_3d_border_color_state_t;   /* 16B, 64B-aligned */
typedef struct { uint32_t dw[3]; }  intelgpu_3d_blend_state_t;          /* 1 + 2 dwords */
typedef struct { uint32_t dw[6]; }  intelgpu_3d_color_calc_state_t;     /* 24B */
typedef struct { uint32_t dw[16]; } intelgpu_3d_sf_clip_viewport_t;     /* 64B */
typedef struct { uint32_t dw[2]; }  intelgpu_3d_scissor_rect_t;         /* 8B */
typedef struct { uint32_t dw[2]; }  intelgpu_3d_cc_viewport_t;          /* 8B */

void intelgpu_3d_build_render_surface_state(intelgpu_3d_render_surface_state_t *s,
                                            uint32_t va, uint32_t width, uint32_t height,
                                            uint32_t pitch_bytes, uint32_t format,
                                            uint32_t mocs_index);
void intelgpu_3d_build_texture_surface_state(intelgpu_3d_render_surface_state_t *s,
                                             uint32_t va, uint32_t width, uint32_t height,
                                             uint32_t pitch_bytes, uint32_t format,
                                             uint32_t mocs_index);
void intelgpu_3d_build_binding_table_entry(intelgpu_3d_binding_table_state_t *e,
                                           uint32_t surface_state_offset);
void intelgpu_3d_build_sampler_state(intelgpu_3d_sampler_state_t *s, bool linear,
                                     uint32_t address_u, uint32_t address_v);
/* Border-aware variant: border_color_offset is a 64B-aligned byte offset from
 * DynamicStateBaseAddress to a SAMPLER_BORDER_COLOR_STATE, or 0 when neither
 * axis uses D3D BORDER addressing. */
void intelgpu_3d_build_sampler_state_border(intelgpu_3d_sampler_state_t *s, bool linear,
                                            uint32_t address_u, uint32_t address_v,
                                            uint32_t border_color_offset);
void intelgpu_3d_build_border_color_state(intelgpu_3d_border_color_state_t *s,
                                          uint32_t packed_argb);
void intelgpu_3d_build_sampler_state_disabled(intelgpu_3d_sampler_state_t *s);
void intelgpu_3d_build_blend_state(intelgpu_3d_blend_state_t *s, bool blend,
                                   uint32_t src_factor, uint32_t dst_factor,
                                   uint32_t color_op, uint32_t src_alpha_factor,
                                   uint32_t dst_alpha_factor, uint32_t alpha_op,
                                   bool independent_alpha, uint32_t color_mask);
void intelgpu_3d_build_color_calc_state(intelgpu_3d_color_calc_state_t *s);
void intelgpu_3d_build_sf_clip_viewport(intelgpu_3d_sf_clip_viewport_t *s,
                                        uint32_t vx, uint32_t vy, uint32_t vw, uint32_t vh,
                                        float minz, float maxz);
void intelgpu_3d_build_scissor_rect(intelgpu_3d_scissor_rect_t *s,
                                    uint32_t xmin, uint32_t ymin, uint32_t xmax, uint32_t ymax);
void intelgpu_3d_build_cc_viewport(intelgpu_3d_cc_viewport_t *s, float minz, float maxz);

/* ---- D3D -> Gen9 maps --------------------------------------------------- */
bool intelgpu_3d_map_compare(uint32_t d3d_compare, uint32_t *gen9_compare);
bool intelgpu_3d_map_blend_factor(uint32_t d3d_factor, uint32_t *gen9_factor);
bool intelgpu_3d_map_blend_op(uint32_t d3d_op, uint32_t *gen9_op);

/* ---- helpers: pitch / compilation / validation -------------------------- */
uint32_t intelgpu_3d_align64(uint32_t v);
uint32_t intelgpu_3d_staging_pitch(uint32_t width); /* align64(width * 4) */
bool intelgpu_3d_validate_draw(const gpu3d_draw_t *d, char *why, size_t why_cap);
bool intelgpu_3d_compile_program(const gpu3d_draw_t *d,
                                 uint32_t *vs_words, uint32_t vs_cap_words,
                                 uint32_t *ps_words, uint32_t ps_cap_words,
                                 intelgpu_3d_program_t *prog,
                                 char *why, size_t why_cap);
bool intelgpu_3d_pack_shader_code(const intelgpu_3d_program_t *prog,
                                  const uint32_t *vs_words, const uint32_t *ps_words,
                                  void *dst, uint32_t dst_bytes);
void intelgpu_3d_desc_from_draw(const gpu3d_draw_t *d, const intelgpu_3d_program_t *prog,
                                intelgpu_3d_state_desc_t *desc);
bool intelgpu_3d_fill_state_memory(const intelgpu_3d_state_desc_t *desc,
                                   const intelgpu_3d_gpu_layout_t *gpu,
                                   void *state_mem, uint32_t state_bytes);
bool intelgpu_3d_build_draw_batch(const intelgpu_3d_state_desc_t *desc,
                                  const intelgpu_3d_gpu_layout_t *gpu,
                                  uint32_t *batch, uint32_t batch_cap_words,
                                  uint32_t *out_nwords, char *why, size_t why_cap);

/* ---- individual Gen9 packet builders ------------------------------------ */
typedef struct {
    uint32_t general_va, surface_va, dynamic_va, indirect_va, instruction_va;
    uint32_t general_pages, dynamic_pages, indirect_pages, instruction_pages;
    uint32_t mocs_index;
} intelgpu_3d_state_base_t;

typedef struct {
    uint32_t va, size, pitch, index, mocs_index;
} intelgpu_3d_vertex_buffer_t;

typedef struct {
    uint32_t format, source_offset, buffer_index;
    uint32_t comp[4]; /* Gen9 VFCOMP_* controls for components 0..3 */
} intelgpu_3d_vertex_element_t;

typedef struct {
    uint32_t kernel_offset;        /* bytes, 64B aligned */
    uint32_t urb_read_offset, urb_read_length, urb_grf_start;
    uint32_t urb_output_offset, urb_output_length;
    uint32_t max_threads;          /* encoded field value (threads - 1) */
    uint32_t binding_table_count, sampler_count;
    bool enable, simd8;
} intelgpu_3d_vs_state_t;

typedef struct {
    uint32_t kernel_offset;        /* bytes, 64B aligned */
    uint32_t setup_grf_start;
    uint32_t max_threads;          /* encoded field value (threads - 1) */
    uint32_t binding_table_count, sampler_count;
    uint32_t num_varyings;
    bool valid;
} intelgpu_3d_ps_state_t;

typedef struct {
    bool enable;                   /* false -> SURFTYPE_NULL null depth buffer */
    uint32_t va, width, height, pitch;
    uint32_t mocs_index;
} intelgpu_3d_depth_state_t;

void intelgpu_3d_emit_pipe_control(intelgpu_3d_writer_t *w, uint32_t flags,
                                   uint32_t addr_lo, uint32_t addr_hi,
                                   uint32_t imm_lo, uint32_t imm_hi);
void intelgpu_3d_emit_pipeline_select(intelgpu_3d_writer_t *w);
void intelgpu_3d_emit_state_base_address(intelgpu_3d_writer_t *w,
                                         const intelgpu_3d_state_base_t *s);
void intelgpu_3d_emit_urb_vs(intelgpu_3d_writer_t *w, uint32_t entries,
                             uint32_t alloc_chunks, uint32_t start_addr);
void intelgpu_3d_emit_urb_hs(intelgpu_3d_writer_t *w, uint32_t entries,
                             uint32_t alloc_chunks, uint32_t start_addr);
void intelgpu_3d_emit_urb_ds(intelgpu_3d_writer_t *w, uint32_t entries,
                             uint32_t alloc_chunks, uint32_t start_addr);
void intelgpu_3d_emit_urb_gs(intelgpu_3d_writer_t *w, uint32_t entries,
                             uint32_t alloc_chunks, uint32_t start_addr);
void intelgpu_3d_emit_vf(intelgpu_3d_writer_t *w);
void intelgpu_3d_emit_vf_topology(intelgpu_3d_writer_t *w, uint32_t topology);
void intelgpu_3d_emit_vf_instancing(intelgpu_3d_writer_t *w, uint32_t element,
                                    bool enable, uint32_t step_rate);
void intelgpu_3d_emit_vf_sgvs(intelgpu_3d_writer_t *w);
void intelgpu_3d_emit_vertex_buffers(intelgpu_3d_writer_t *w,
                                     const intelgpu_3d_vertex_buffer_t *vbs, uint32_t count);
void intelgpu_3d_emit_vertex_elements(intelgpu_3d_writer_t *w,
                                      const intelgpu_3d_vertex_element_t *els, uint32_t count);
void intelgpu_3d_emit_index_buffer(intelgpu_3d_writer_t *w, uint32_t va,
                                   uint32_t size_bytes, uint32_t format,
                                   uint32_t mocs_index);
void intelgpu_3d_emit_vs(intelgpu_3d_writer_t *w, const intelgpu_3d_vs_state_t *s);
void intelgpu_3d_emit_ps(intelgpu_3d_writer_t *w, const intelgpu_3d_ps_state_t *s);
void intelgpu_3d_emit_ps_extra(intelgpu_3d_writer_t *w, bool attribute_enable);
void intelgpu_3d_emit_ps_blend(intelgpu_3d_writer_t *w, bool blend,
                               uint32_t src_factor, uint32_t dst_factor,
                               uint32_t src_alpha_factor, uint32_t dst_alpha_factor,
                               bool independent_alpha);
void intelgpu_3d_emit_wm(intelgpu_3d_writer_t *w, uint32_t bary_interp_mode);
void intelgpu_3d_emit_sf(intelgpu_3d_writer_t *w);
void intelgpu_3d_emit_clip(intelgpu_3d_writer_t *w, bool d3d_api_mode);
void intelgpu_3d_emit_sbe(intelgpu_3d_writer_t *w, uint32_t num_attrs,
                          uint32_t read_offset, uint32_t read_length);
void intelgpu_3d_emit_sbe_swiz(intelgpu_3d_writer_t *w,
                               const uint8_t *source_attrs, uint32_t num_attrs);
void intelgpu_3d_emit_raster(intelgpu_3d_writer_t *w, uint32_t cull_mode,
                             bool front_ccw);
void intelgpu_3d_emit_multisample(intelgpu_3d_writer_t *w);
void intelgpu_3d_emit_sample_mask(intelgpu_3d_writer_t *w, uint32_t mask);
void intelgpu_3d_emit_depth_buffer(intelgpu_3d_writer_t *w,
                                   const intelgpu_3d_depth_state_t *s);
void intelgpu_3d_emit_stencil_buffer(intelgpu_3d_writer_t *w);
void intelgpu_3d_emit_wm_depth_stencil(intelgpu_3d_writer_t *w, bool depth_test,
                                       bool depth_write, uint32_t compare);
void intelgpu_3d_emit_drawing_rectangle(intelgpu_3d_writer_t *w,
                                        uint32_t xmin, uint32_t ymin,
                                        uint32_t xmax, uint32_t ymax);
void intelgpu_3d_emit_viewport_ptr_sf_clip(intelgpu_3d_writer_t *w, uint32_t offset);
void intelgpu_3d_emit_viewport_ptr_cc(intelgpu_3d_writer_t *w, uint32_t offset);
void intelgpu_3d_emit_scissor_ptr(intelgpu_3d_writer_t *w, uint32_t offset);
void intelgpu_3d_emit_cc_state_ptr(intelgpu_3d_writer_t *w, uint32_t offset);
void intelgpu_3d_emit_blend_state_ptr(intelgpu_3d_writer_t *w, uint32_t offset);
void intelgpu_3d_emit_sampler_ptr_ps(intelgpu_3d_writer_t *w, uint32_t offset);
void intelgpu_3d_emit_binding_table_ptr_ps(intelgpu_3d_writer_t *w, uint32_t offset);
void intelgpu_3d_emit_binding_table_ptr_vs(intelgpu_3d_writer_t *w, uint32_t offset);
void intelgpu_3d_emit_constant_vs(intelgpu_3d_writer_t *w, const uint32_t lengths[4],
                                  const uint32_t addrs[4]);
void intelgpu_3d_emit_constant_ps(intelgpu_3d_writer_t *w, const uint32_t lengths[4],
                                  const uint32_t addrs[4]);
void intelgpu_3d_emit_primitive(intelgpu_3d_writer_t *w, uint32_t topology,
                                uint32_t vertex_count, uint32_t instance_count);

/* ---- gpu3d_backend_t front end + internal status helpers ---------------- */
extern const gpu3d_backend_t gpu3d_intel_backend;
bool intelgpu_3d_available_internal(void);
const char *intelgpu_3d_status_internal(void);
void intelgpu_3d_diagnostics_internal(char *out, size_t cap);
/* Deterministic hardware bring-up self-test: one full-target non-textured
 * draw with a constant colour plus a depth-write check.  Runs once during
 * backend init (and from host tests); any mismatch leaves the CPU fallback in
 * charge. */
bool intelgpu_3d_selftest_internal(void);
bool intelgpu_3d_selftest_passed_internal(void);
const char *intelgpu_3d_selftest_status_internal(void);
/* Release resident staging objects (host tests / explicit teardown).  Never
 * call while a batch may still reference them. */
void intelgpu_3d_cache_release_internal(void);

#endif
