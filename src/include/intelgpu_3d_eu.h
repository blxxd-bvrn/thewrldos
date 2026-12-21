/* Minimal Gen9 (Skylake/Kaby/Coffee/Comet Lake) EU machine-code encoder and
 * SM3-subset compiler for the Intel 3D backend.  Only new, host-testable code:
 * no GPU access is required to compile shaders or inspect the 128-bit
 * uncompacted Align1 instructions.  Unsupported SM3 constructs return false
 * so the caller can keep the draw on the CPU renderer.
 *
 * Opcode values are the Gen9 hardware opcodes (Mesa pre-Xe / PRM Vol 7):
 *   MOV=1 ADD=64 MUL=65 MATH=56 FRC=67 DP4=84 DP3=86 PLN=90 MAD=91
 *   NOP=126 SEND=49 (SEND with SFID 2 = sampler messages).
 * Align1, SIMD8 (exec size field 3 at bits 23:21), 32-bit float data.
 *
 * GRF/register conventions used by the compiler:
 *   - A GRF is 32 bytes = eight 32-bit channels.  SIMD8 scalar instructions
 *     therefore operate on one component across eight vertices/pixels in one
 *     dense GRF (<8;8,1>, encoded vstride=4, width=3, hstride=1).
 *   - An SM3 vec4 register maps to four consecutive GRFs, one per component
 *     (SoA): component x = base+0, y = base+1, z = base+2, w = base+3.
 *   - Align1 byte subregister offsets are stored in the SubRegNum fields.
 *   - The SEND EOT message payload starts at g112; g112..g127 is reserved.
 *
 * VS layout:
 *   g0..g1        thread header / URB handle (R1 is copied to the message header)
 *   g2..          pushed vertex input slots, four GRFs per slot
 *   ...           SM3 temporaries, then output blocks (POSITION + varyings)
 *   g112..        URB write payload: header (g112, copy of R1), POSITION
 *                 (g113..g116), varying outputs sorted by semantic ascending.
 *   SEND SFID 6, SIMD8 URB write, header present, VUE offset 1,
 *   mlen = 1 + 4*slots (slots = POSITION + varying vec4 slots, max 3 so the
 *   whole payload stays in g112..g127).  slots > 3 is rejected.
 *   The epilogue folds the D3D9 -> D3D10 half-pixel undo
 *     X += W * (1/view_w), Y -= W * (1/view_h)
 *   using viewport_consts[0] = 1/view_w, viewport_consts[1] = 1/view_h
 *   (NULL means zero correction).
 *
 * PS layout:
 *   g0..g1        thread header / pixel X,Y masks
 *   g2..g3        perspective pixel barycentric deltas (delta_x=R2, delta_y=R3)
 *   g4..          setup-data GRFs, two GRFs per used input semantic (compact
 *                 ascending semantic order): component c lives at
 *                 g4 + 2*slot + (c/2), byte subreg 16*(c%2).
 *   ...           interpolated input vec4 blocks (four GRFs per semantic slot)
 *   ...           temporaries and scratch
 *   g112..g115    RGBA render-target payload (R=112, G=113, B=114, A=115),
 *                 initialized to zero and written directly by the body.
 *   Prolog emits one PLN(8) per component of every used input semantic from
 *   the setup-data GRF (scalar broadcast) and R2 (<8;8,1>; hardware uses the
 *   implied R3 delta vector).  Ends with SEND SFID 5, headerless EOT, mlen=4,
 *   descriptor 0x88031400.
 */
#ifndef INTELGPU_3D_EU_H
#define INTELGPU_3D_EU_H
#include "types.h"
#include "gpu3d.h"

/* Hardware opcode numbers used by this encoder (Gen9 / pre-Xe). */
#define INTELGPU_EU_OP_SEND 49u
#define INTELGPU_EU_OP_MATH 56u
#define INTELGPU_EU_OP_ADD  64u
#define INTELGPU_EU_OP_MUL  65u
#define INTELGPU_EU_OP_FRC  67u
#define INTELGPU_EU_OP_DP4  84u
#define INTELGPU_EU_OP_DP3  86u
#define INTELGPU_EU_OP_PLN  90u
#define INTELGPU_EU_OP_MAD  91u
#define INTELGPU_EU_OP_NOP  126u
#define INTELGPU_EU_OP_MOV  1u

/* Gen9 register-file encodings. */
#define INTELGPU_EU_FILE_ARF 0u
#define INTELGPU_EU_FILE_GRF 1u
#define INTELGPU_EU_FILE_MRF 2u
#define INTELGPU_EU_FILE_IMM 3u

/* Gen9 (pre-Gen11) register hardware types. */
#define INTELGPU_EU_TYPE_UD 0u
#define INTELGPU_EU_TYPE_D  1u
#define INTELGPU_EU_TYPE_F  7u

/* Align1 region encoding: vstride values are 0,1,2,4,8,... packed as
 * 0,1,2,3,4,...; width values are 1,2,4,8,16 packed as 0,1,2,3,4;
 * hstride values are 0,1,2,4 packed as 0,1,2,3. */
#define INTELGPU_EU_VSTRIDE_8 4u
#define INTELGPU_EU_WIDTH_8   3u
#define INTELGPU_EU_HSTRIDE_1 1u

/* MATH function control (bits 27:24 of the MATH instruction). */
#define INTELGPU_EU_MATH_INV 1u
#define INTELGPU_EU_MATH_LOG 2u
#define INTELGPU_EU_MATH_EXP 3u
#define INTELGPU_EU_MATH_RSQ 5u

/* PS render-target write descriptor: EOT, mlen=4, headerless, last RT,
 * render-target write message type (0xC), message control 0x14. */
#define INTELGPU_EU_RT_WRITE_DESC 0x88031400u

/* Reserved EOT payload start GRF. */
#define INTELGPU_EU_EOT_GRF 112u

/* One Gen9 operand.  subreg is the Align1 byte subregister offset (0..31);
 * for scalar broadcasts the component byte offset is 4*component.  Negate and
 * abs are source modifiers.  For file == IMM, imm holds the 32-bit immediate
 * (placed in instruction bits 127:96); hw_type is the immediate type. */
typedef struct {
    uint8_t file;
    uint8_t hw_type;
    uint8_t reg;
    uint8_t subreg;
    uint8_t hstride;
    uint8_t width;
    uint8_t vstride;
    uint8_t negate;
    uint8_t abs;
    uint8_t address_mode; /* 0 = direct */
    uint32_t imm;
} intelgpu_eu_reg_t;

typedef struct {
    uint32_t input_count;       /* declared/used SM3 input registers */
    uint32_t output_count;      /* declared/used SM3 output registers */
    uint32_t semantic_count;    /* distinct generic semantics */
    uint32_t constant_rows;     /* highest known constant row + 1 (0 = none) */
    uint32_t constant_rows_used;/* highest CONST row read + 1 (0 = none) */
    uint32_t grf_used;          /* high-water GRF count incl. EOT payload */
    uint32_t grf_limit;         /* 128 (EOT payload starts at 112) */
    uint32_t temp_grfs;         /* GRFs allocated for SM3 temporaries */
    uint32_t sampler_count;     /* distinct PS sampler slots used */
    uint32_t max_sampler;       /* highest PS sampler slot + 1 (0 = none) */
    uint32_t instruction_count; /* emitted 128-bit instructions */
    bool pixel;
    bool error;
} intelgpu_eu_meta_t;

/* ---------------- 128-bit instruction encoder ---------------- */

/* Encode one 1/2-source ALU instruction (or 1-src MOV/FRC/MATH) into four
 * little-endian 32-bit words (instruction bits 0..31, 32..63, 64..95,
 * 96..127).  exec_size is the encoded field (3 = SIMD8).  cond_math is written
 * to bits 27:24 (MATH function or conditional modifier).  src1 may be NULL.
 * An immediate source must have file == INTELGPU_EU_FILE_IMM; src0 immediates
 * are for one-source instructions, src1 immediates for two-source ones. */
void intelgpu_eu_encode_alu(uint32_t out[4], uint8_t opcode, uint8_t exec_size,
                            uint8_t cond_math, const intelgpu_eu_reg_t *dst,
                            const intelgpu_eu_reg_t *src0,
                            const intelgpu_eu_reg_t *src1, bool saturate);

void intelgpu_eu_encode_mov(uint32_t out[4], const intelgpu_eu_reg_t *dst,
                            const intelgpu_eu_reg_t *src0);
void intelgpu_eu_encode_add(uint32_t out[4], const intelgpu_eu_reg_t *dst,
                            const intelgpu_eu_reg_t *src0,
                            const intelgpu_eu_reg_t *src1);
/* Gen9 has no separate SUB opcode: SUB is ADD with src1 negated. */
void intelgpu_eu_encode_sub(uint32_t out[4], const intelgpu_eu_reg_t *dst,
                            const intelgpu_eu_reg_t *src0,
                            const intelgpu_eu_reg_t *src1);
void intelgpu_eu_encode_mul(uint32_t out[4], const intelgpu_eu_reg_t *dst,
                            const intelgpu_eu_reg_t *src0,
                            const intelgpu_eu_reg_t *src1);
void intelgpu_eu_encode_pln(uint32_t out[4], const intelgpu_eu_reg_t *dst,
                            const intelgpu_eu_reg_t *src0,
                            const intelgpu_eu_reg_t *src1);
void intelgpu_eu_encode_nop(uint32_t out[4]);

/* SEND instruction (hardware opcode 49).  descriptor includes the EOT bit
 * (bit 31 of the value is instruction bit 127); bits 30:0 go to the
 * descriptor field bits 126:96.  sfid goes to bits 27:24.  src0 is the
 * message payload base GRF/operand.  dst/src0 use UD type and the descriptor
 * source is IMM/UD, matching Mesa's pre-Xe SEND encoding. */
void intelgpu_eu_encode_send(uint32_t out[4], uint8_t sfid, uint8_t exec_size,
                             const intelgpu_eu_reg_t *dst,
                             const intelgpu_eu_reg_t *src0,
                             uint32_t descriptor);

/* Gen9 URB SIMD8 write descriptor (SFID 6): EOT, header present, VUE offset 1,
 * mlen = 1 + 4*slots, channel-mask-present clear.  Returns 0 for invalid slots
 * (must be 1..3 so mlen <= 13 and the payload fits g112..g127). */
uint32_t intelgpu_eu_urb_write_desc(uint32_t slots);
uint32_t intelgpu_eu_rt_write_desc(void);
/* Gen9 sampling-engine message descriptor for SEND SFID 2: SIMD8, 32-bit
 * return, 4-GRF response, no header.  bti is the surface binding-table index
 * (render target is BTI 0, texture slot s uses BTI s+1); explicit_lod selects
 * SAMPLE_LOD (payload [LOD,U,V], mlen 3) instead of SAMPLE ([U,V], mlen 2). */
uint32_t intelgpu_eu_sampler_desc(uint32_t bti, uint32_t sampler, bool explicit_lod);

/* ---------------- SM3 subset compiler ---------------- */

/* Compile stage->words/nwords into uncompacted Gen9 EU instructions.
 * pixel == false compiles a vertex shader, pixel == true a pixel shader.
 * viewport_consts is NULL or { 1/view_w, 1/view_h } for the VS epilogue.
 * out_words receives 4 words per instruction.  On any failure false is
 * returned and out_words is not modified (a counting pass validates capacity
 * before emission).  why receives a short diagnostic when non-NULL. */
bool intelgpu_eu_compile(const gpu3d_stage_t *stage, bool pixel,
                         const float *viewport_consts,
                         uint32_t out_words[], uint32_t cap_words,
                         uint32_t *out_nwords, intelgpu_eu_meta_t *meta,
                         char *why, size_t why_cap);

#endif
