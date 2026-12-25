/* AMD GCN1..GCN4 (GFX6/7 SI and GFX8 VI) instruction encoders and a bounded
 * legacy SM3-subset shader compiler for the AMD 3D backend.
 *
 * GCN1/GCN2 use the SI VOP/SOP encodings; GCN3/GCN4 (Tonga/Fiji/Carrizo and
 * Polaris, DCE10/11) use the VI (GFX8) encodings.  All encoders are pure bit
 * packing and require no GPU access, so they can be validated on the host.
 * Unsupported SM3 constructs fail closed and leave the draw on the CPU
 * renderer.
 *
 * Instruction encodings follow the public GCN ISA / LLVM AMDGPU definitions:
 *   VOP1/VOP2/VOP3 (e64 form is used uniformly for FP ALU), SOP1/SOP2,
 *   SOPP, VINTRP (V_INTERP_P1/P2_F32), MUBUF BUFFER_LOAD_DWORDX4, MIMG
 *   IMAGE_SAMPLE/IMAGE_SAMPLE_L and EXP.
 *
 * VGPR register conventions:
 *   - SM3 vec4 register -> four consecutive VGPRs (x,y,z,w).
 *   - v0/v1 are reserved for hardware inputs (VS: vertex/instance id;
 *     PS: perspective-center interpolation parameters I/J).
 *   - VS user SGPRs: s0..s3 = vertex buffer V# (stride = input_slots*16).
 *   - PS user SGPRs: s0.. = 12 SGPRs (T# 8 + S# 4) per 2D texture, followed
 *     by four dummy SGPRs; the hardware-provided primitive mask is at
 *     s<user_sgprs> and is copied to M0 before V_INTERP.
 */
#ifndef AMDGPU_3D_ISA_H
#define AMDGPU_3D_ISA_H
#include "types.h"
#include "gpu3d.h"

#define AMDGPU_ISA_MAX_SEMANTICS 16u
#define AMDGPU_ISA_MAX_PS_TEXTURES 2u

/* 9-bit VOP source operand encoding. */
#define AMDGPU_ISA_SRC_SGPR(s)  ((uint32_t)((s) & 0xFFu))
#define AMDGPU_ISA_SRC_VGPR(v)  (0x100u | (uint32_t)((v) & 0xFFu))
#define AMDGPU_ISA_SRC_LITERAL  0xFFu
#define AMDGPU_ISA_MOD_ABS      1u
#define AMDGPU_ISA_MOD_NEG      2u

/* SOP1 opcode pairs (GCN1/2 SI, GCN3/4 VI). */
#define AMDGPU_SOP1_MOV_SI 0x03u
#define AMDGPU_SOP1_MOV_VI 0x00u
/* SOPP opcodes (same across GFX6..9). */
#define AMDGPU_SOPP_NOP     0x00u
#define AMDGPU_SOPP_ENDPGM  0x01u
#define AMDGPU_SOPP_WAITCNT 0x0Cu
/* M0 special SGPR number. */
#define AMDGPU_SGPR_M0      124u

typedef struct {
    uint32_t input_count;        /* declared/used SM3 inputs */
    uint32_t output_count;       /* declared/used SM3 outputs */
    uint32_t temp_count;         /* distinct SM3 temporaries touched */
    uint32_t semantic_count;     /* generic varyings */
    uint32_t vgpr_used;          /* total VGPRs allocated (rounded group) */
    uint32_t vgpr_limit;         /* 256 */
    uint32_t sgpr_used;          /* total SGPRs allocated (multiple of 8) */
    uint32_t user_sgprs;         /* RSRC2.USER_SGPR */
    uint32_t instruction_count;  /* dwords emitted */
    uint32_t sampler_count;
    uint32_t max_texture;
    uint32_t ps_num_interp;      /* SPI_PS_IN_CONTROL.NUM_INTERP */
    uint8_t  vs_varying_semantics[AMDGPU_ISA_MAX_SEMANTICS];
    uint32_t vs_varying_count;
    uint8_t  ps_varying_semantics[AMDGPU_ISA_MAX_SEMANTICS];
    uint8_t  ps_varying_offsets[AMDGPU_ISA_MAX_SEMANTICS]; /* VS param slot */
    uint32_t ps_varying_count;
    bool pixel;
    bool error;
} amdgpu_isa_meta_t;

/* Pure 32-bit instruction encoders. */
uint32_t amdgpu_isa_sop1(int gen, uint32_t op_si, uint32_t op_vi,
                         uint32_t sdst, uint32_t src);
uint32_t amdgpu_isa_sop2(int gen, uint32_t op_si, uint32_t op_vi,
                         uint32_t sdst, uint32_t src0, uint32_t src1);
uint32_t amdgpu_isa_sopk(int gen, uint32_t op_si, uint32_t op_vi,
                         uint32_t sdst, uint32_t imm16);
uint32_t amdgpu_isa_sopp(uint32_t op, uint32_t simm16);

/* VOP3 e64 encoder.  srcN are 9-bit operands (see AMDGPU_ISA_SRC_*);
 * modsN use AMDGPU_ISA_MOD_*.  Two little-endian dwords are written. */
void amdgpu_isa_vop3(int gen, uint32_t out[2], uint32_t op_si, uint32_t op_vi,
                     uint32_t vdst, uint32_t src0, uint32_t src1, uint32_t src2,
                     uint32_t mods0, uint32_t mods1, uint32_t mods2, bool sat);

/* 32-bit literal inline constant lookup (128..248) or false (use literal). */
bool amdgpu_isa_inline_const(uint32_t bits, uint32_t *code);

/* 64-bit memory/export/attribute encoders. */
void amdgpu_isa_mubuf_encode(uint32_t out[2], int gen, uint32_t op_si,
                             uint32_t op_vi, uint32_t vdata, uint32_t vaddr,
                             uint32_t srsrc, uint32_t soffset, uint32_t offset,
                             bool idxen);
void amdgpu_isa_mimg_encode(uint32_t out[2], uint32_t opcode, uint32_t vdata,
                            uint32_t vaddr, uint32_t srsrc, uint32_t ssamp,
                            uint32_t dmask);
void amdgpu_isa_exp_encode(uint32_t out[2], uint32_t tgt, uint32_t en,
                           const uint32_t src[4], bool done, bool vm);
uint32_t amdgpu_isa_vintrp(uint32_t op, uint32_t vdst, uint32_t vsrc,
                           uint32_t attr, uint32_t chan);

/* Compile one SM3 stage (token stream from shader_gpu) to GCN machine code.
 * pixel selects PS vs VS.  vs_semantics/vs_count is the sorted VS varying
 * semantic list required for PS linkage (NULL/0 for VS).  viewport_consts may
 * be NULL or { 1/view_w, 1/view_h } for the VS half-pixel undo epilogue.
 * The stream is parsed and lowered twice (counting then emission); on any
 * error false is returned, out_words is untouched, and why is filled. */
bool amdgpu_isa_compile(const gpu3d_stage_t *stage, bool pixel, int gen,
                        const float *viewport_consts,
                        const uint8_t *vs_semantics, uint32_t vs_sem_count,
                        uint32_t out_words[], uint32_t cap_words,
                        uint32_t *out_nwords, amdgpu_isa_meta_t *meta,
                        char *why, size_t why_cap);

#endif
