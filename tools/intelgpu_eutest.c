/* Host test for the Gen9 EU encoder and minimal SM3-subset compiler.
 * Build with standard libc + -Isrc/include; no GPU or kernel runtime needed. */
#include "kernel.h"
#include "intelgpu_3d_eu.h"

int printf(const char *, ...);

static int checks, failures;
static void check(const char *name, bool good)
{
    checks++;
    if (!good) { printf("FAIL %s\n", name); failures++; }
}

static uint32_t f2u(float f)
{
    union { float f; uint32_t u; } u;
    u.f = f;
    return u.u;
}

/* ---------------- SM3 token builder ---------------- */
#define MAXW 160
typedef struct { uint32_t w[MAXW]; uint32_t n; } sbuf_t;

enum {
    SMR_TEMP = 0, SMR_INPUT = 1, SMR_CONST = 2, SMR_OUTPUT = 6,
    SMR_COLOR = 8, SMR_SAMPLER = 10
};
enum {
    SMO_MOV = 1, SMO_ADD = 2, SMO_SUB = 3, SMO_MAD = 4, SMO_MUL = 5,
    SMO_DP3 = 8, SMO_DP4 = 9, SMO_FRC = 19, SMO_DCL = 31, SMO_IFC = 41,
    SMO_TEX = 66, SMO_DEF = 81, SMO_TEXL = 95
};
#define SWZ_XYZW 0xE4u

static void sb_put(sbuf_t *b, uint32_t v) { if (b->n < MAXW) b->w[b->n++] = v; }
static void sb_ins(sbuf_t *b, uint32_t op, uint32_t nargs)
{
    sb_put(b, (op & 0xFFFFu) | ((nargs & 15u) << 24));
}
static uint32_t sb_reg(int type, int idx)
{
    return 0x80000000u | (((uint32_t)type & 7u) << 28) |
           (((uint32_t)type & 24u) << 8) | (uint32_t)idx;
}
static uint32_t sb_src(int type, int idx, uint32_t swz, uint32_t mod)
{
    return sb_reg(type, idx) | ((swz & 0xFFu) << 16) | ((mod & 0xFu) << 24);
}
static uint32_t sb_dst(int type, int idx, uint32_t mask, uint32_t sat)
{
    return sb_reg(type, idx) | ((mask & 15u) << 16) | ((sat & 1u) << 20);
}
static void sb_header(sbuf_t *b, bool pixel)
{
    b->n = 0;
    sb_put(b, pixel ? 0xFFFF0300u : 0xFFFE0300u);
}
static void sb_dcl(sbuf_t *b, uint32_t usage, int type, int idx)
{
    sb_ins(b, SMO_DCL, 2);
    sb_put(b, usage);
    sb_put(b, sb_dst(type, idx, 15, 0));
}
static void sb_def(sbuf_t *b, int row, float x, float y, float z, float w)
{
    sb_ins(b, SMO_DEF, 5);
    sb_put(b, sb_dst(SMR_CONST, row, 15, 0));
    sb_put(b, f2u(x)); sb_put(b, f2u(y)); sb_put(b, f2u(z)); sb_put(b, f2u(w));
}
static void sb_op1(sbuf_t *b, int op, int dtyp, int didx, uint32_t mask,
                   int styp, int sidx, uint32_t swz, uint32_t mod)
{
    sb_ins(b, (uint32_t)op, 2);
    sb_put(b, sb_dst(dtyp, didx, mask, 0));
    sb_put(b, sb_src(styp, sidx, swz, mod));
}
static void sb_op2(sbuf_t *b, int op, int dtyp, int didx, uint32_t mask,
                   int s0typ, int s0idx, uint32_t s0swz, uint32_t s0mod,
                   int s1typ, int s1idx, uint32_t s1swz, uint32_t s1mod)
{
    sb_ins(b, (uint32_t)op, 3);
    sb_put(b, sb_dst(dtyp, didx, mask, 0));
    sb_put(b, sb_src(s0typ, s0idx, s0swz, s0mod));
    sb_put(b, sb_src(s1typ, s1idx, s1swz, s1mod));
}
static void sb_op3(sbuf_t *b, int op, int dtyp, int didx, uint32_t mask,
                   int s0typ, int s0idx, uint32_t s0swz, uint32_t s0mod,
                   int s1typ, int s1idx, uint32_t s1swz, uint32_t s1mod,
                   int s2typ, int s2idx, uint32_t s2swz, uint32_t s2mod)
{
    sb_ins(b, (uint32_t)op, 4);
    sb_put(b, sb_dst(dtyp, didx, mask, 0));
    sb_put(b, sb_src(s0typ, s0idx, s0swz, s0mod));
    sb_put(b, sb_src(s1typ, s1idx, s1swz, s1mod));
    sb_put(b, sb_src(s2typ, s2idx, s2swz, s2mod));
}
static void sb_end(sbuf_t *b) { sb_put(b, 0xFFFFu); }
static gpu3d_stage_t sb_stage(sbuf_t *b)
{
    gpu3d_stage_t s;
    memset(&s, 0, sizeof s);
    s.words = b->w;
    s.nwords = b->n;
    return s;
}

/* ---------------- EU instruction field readers ---------------- */
static uint32_t iw_op(const uint32_t *w) { return w[0] & 0x7Fu; }
static uint32_t iw_exec(const uint32_t *w) { return (w[0] >> 21) & 7u; }
static uint32_t iw_sfid(const uint32_t *w) { return (w[0] >> 24) & 0xFu; }
static uint32_t iw_dst_reg(const uint32_t *w) { return (w[1] >> 21) & 0xFFu; }
static uint32_t iw_dst_file(const uint32_t *w) { return (w[1] >> 3) & 3u; }
static uint32_t iw_dst_hstride(const uint32_t *w) { return (w[1] >> 29) & 3u; }
static uint32_t iw_src0_file(const uint32_t *w) { return (w[1] >> 9) & 3u; }
static uint32_t iw_src0_reg(const uint32_t *w) { return (w[2] >> 5) & 0xFFu; }
static uint32_t iw_src0_subreg(const uint32_t *w) { return w[2] & 0x1Fu; }
static uint32_t iw_src0_hstride(const uint32_t *w) { return (w[2] >> 16) & 3u; }
static uint32_t iw_src0_width(const uint32_t *w) { return (w[2] >> 18) & 7u; }
static uint32_t iw_src0_vstride(const uint32_t *w) { return (w[2] >> 21) & 0xFu; }
static uint32_t iw_src1_file(const uint32_t *w) { return (w[2] >> 25) & 3u; }
static uint32_t iw_desc(const uint32_t *w) { return w[3]; }

/* ---------------- encoder operand constructors ---------------- */
static intelgpu_eu_reg_t dense(int nr)
{
    intelgpu_eu_reg_t r;
    memset(&r, 0, sizeof r);
    r.file = INTELGPU_EU_FILE_GRF;
    r.hw_type = INTELGPU_EU_TYPE_F;
    r.reg = (uint8_t)nr;
    r.hstride = 1; r.width = 3; r.vstride = 4;
    return r;
}
static intelgpu_eu_reg_t scalar(int nr, uint8_t byte_subreg)
{
    intelgpu_eu_reg_t r;
    memset(&r, 0, sizeof r);
    r.file = INTELGPU_EU_FILE_GRF;
    r.hw_type = INTELGPU_EU_TYPE_F;
    r.reg = (uint8_t)nr;
    r.subreg = byte_subreg;
    return r;
}
static intelgpu_eu_reg_t null_reg(void)
{
    intelgpu_eu_reg_t r;
    memset(&r, 0, sizeof r);
    r.file = INTELGPU_EU_FILE_ARF;
    r.hw_type = INTELGPU_EU_TYPE_F;
    r.hstride = 1; r.width = 3; r.vstride = 4;
    return r;
}

static bool words_eq(const uint32_t *a, const uint32_t *b, int n)
{
    for (int i = 0; i < n; i++) if (a[i] != b[i]) return false;
    return true;
}

static void test_encoder(void)
{
    uint32_t w[4];
    intelgpu_eu_reg_t d5 = dense(5), s2 = dense(2), s3 = dense(3);
    intelgpu_eu_reg_t d10 = dense(10), sc4 = scalar(4, 0), sc5 = scalar(5, 16);
    intelgpu_eu_reg_t d112 = dense(112), nul = null_reg();

    /* Hand-checked words (bits 0..31, 32..63, 64..95, 96..127):
     *   file/type: dst GRF/F in dword1 bits 3/5, src0 GRF/F in dword1 bits 9/11,
     *   src1 GRF/F in dword2 bits 25/27; dense region vstride=4,width=3,
     *   hstride=1; subreg in bytes.
     * MOV g5, g2      = 00600001 20a03ae8 008d0040 00000000
     * ADD g5, g2, g3  = 00600040 20a03ae8 3a8d0040 008d0060
     * MUL g5, g2, g3  = 00600041 20a03ae8 3a8d0040 008d0060
     * PLN g10, g4<0;1,0>, g2<8;8,1> = 0060005a 21403ae8 3a000080 008d0040 */
    static const uint32_t exp_mov[4] = { 0x00600001u, 0x20A03AE8u, 0x008D0040u, 0x00000000u };
    static const uint32_t exp_add[4] = { 0x00600040u, 0x20A03AE8u, 0x3A8D0040u, 0x008D0060u };
    static const uint32_t exp_mul[4] = { 0x00600041u, 0x20A03AE8u, 0x3A8D0040u, 0x008D0060u };
    static const uint32_t exp_pln[4] = { 0x0060005Au, 0x21403AE8u, 0x3A000080u, 0x008D0040u };
    static const uint32_t exp_pln_s1[4] = { 0x0060005Au, 0x21403AE8u, 0x3A0000B0u, 0x008D0040u };
    /* SEND (opcode 49) uses UD types for dst/src0 and the IMM descriptor. */
    static const uint32_t exp_send_rt[4] = { 0x05600031u, 0x20000200u, 0x068D0E00u, 0x88031400u };

    intelgpu_eu_encode_mov(w, &d5, &s2);
    check("encoding MOV", words_eq(w, exp_mov, 4));
    intelgpu_eu_encode_add(w, &d5, &s2, &s3);
    check("encoding ADD", words_eq(w, exp_add, 4));
    intelgpu_eu_encode_mul(w, &d5, &s2, &s3);
    check("encoding MUL", words_eq(w, exp_mul, 4));
    intelgpu_eu_encode_pln(w, &d10, &sc4, &s2);
    check("encoding PLN", words_eq(w, exp_pln, 4));
    intelgpu_eu_encode_pln(w, &d10, &sc5, &s2);
    check("encoding PLN odd half", words_eq(w, exp_pln_s1, 4));

    /* Field-level checks for MOV. */
    intelgpu_eu_encode_mov(w, &d5, &s2);
    check("MOV opcode 1", iw_op(w) == INTELGPU_EU_OP_MOV);
    check("MOV exec SIMD8 field 3", iw_exec(w) == 3);
    check("MOV Align1 bit8 clear", (w[0] & (1u << 8)) == 0);
    check("MOV dst GRF file/type", iw_dst_file(w) == 1 && ((w[1] >> 5) & 0xFu) == 7);
    check("MOV dst hstride/subreg/reg", iw_dst_hstride(w) == 1 &&
          ((w[1] >> 16) & 0x1Fu) == 0 && iw_dst_reg(w) == 5);
    check("MOV src0 GRF/type/reg", iw_src0_file(w) == 1 &&
          ((w[1] >> 11) & 0xFu) == 7 && iw_src0_reg(w) == 2);
    check("MOV src0 dense region", iw_src0_hstride(w) == 1 &&
          iw_src0_width(w) == 3 && iw_src0_vstride(w) == 4);
    check("MOV no src1 region", w[3] == 0);

    /* SEND RT write EOT: SFID 5, SIMD8, payload g112, descriptor 0x88031400. */
    intelgpu_eu_encode_send(w, 5, 3, &nul, &d112, intelgpu_eu_rt_write_desc());
    check("encoding SEND RT", words_eq(w, exp_send_rt, 4));
    check("SEND opcode 49 / exec 3 / SFID 5",
          iw_op(w) == 49 && iw_exec(w) == 3 && iw_sfid(w) == 5);
    check("SEND payload GRF 112 dense", iw_src0_reg(w) == 112 && iw_src0_file(w) == 1 &&
          iw_src0_hstride(w) == 1 && iw_src0_width(w) == 3 && iw_src0_vstride(w) == 4);
    check("SEND null dest ARF/UD", iw_dst_file(w) == 0 && ((w[1] >> 5) & 0xFu) == 0);
    check("SEND descriptor EOT/mlen/header/rt",
          iw_desc(w) == 0x88031400u &&
          (iw_desc(w) & 0x80000000u) != 0 &&
          ((iw_desc(w) >> 25) & 0xFu) == 4 &&
          ((iw_desc(w) >> 19) & 1u) == 0);

    /* URB SIMD8 write descriptor: SFID 6, slots=2 -> mlen=9, VUE offset 1. */
    uint32_t ud = intelgpu_eu_urb_write_desc(2);
    check("URB desc slots=2", ud == 0x92080017u);
    check("URB desc fields", (ud & 0x80000000u) != 0 && ((ud >> 25) & 0xFu) == 9 &&
          ((ud >> 19) & 1u) == 1 && ((ud >> 4) & 0x7FFu) == 1 && (ud & 0xFu) == 7);
    check("URB desc rejects slots 0/4", intelgpu_eu_urb_write_desc(0) == 0 &&
          intelgpu_eu_urb_write_desc(4) == 0);
    check("URB desc slots=1", intelgpu_eu_urb_write_desc(1) == 0x8A080017u);
    intelgpu_eu_encode_nop(w);
    check("NOP encoding", w[0] == 126u && w[1] == 0 && w[2] == 0 && w[3] == 0);
}

static void test_vs_passthrough(void)
{
    sbuf_t b;
    sb_header(&b, false);
    sb_dcl(&b, 0x80000005u | (0u << 16), SMR_INPUT, 0);
    sb_dcl(&b, 0x80000005u | (1u << 16), SMR_INPUT, 1);
    sb_dcl(&b, 0x80000000u, SMR_OUTPUT, 0);
    sb_dcl(&b, 0x80000005u | (0u << 16), SMR_OUTPUT, 1);
    sb_op1(&b, SMO_MOV, SMR_OUTPUT, 0, 15, SMR_INPUT, 0, SWZ_XYZW, 0);
    sb_op1(&b, SMO_MOV, SMR_OUTPUT, 1, 15, SMR_INPUT, 1, SWZ_XYZW, 0);
    sb_end(&b);
    gpu3d_stage_t st = sb_stage(&b);
    float vc[2] = { 1.0f / 640.0f, 1.0f / 480.0f };
    uint32_t out[512];
    char why[128];
    intelgpu_eu_meta_t meta;
    uint32_t nw = 0;

    bool ok = intelgpu_eu_compile(&st, false, vc, out, (uint32_t)ARRAY_LEN(out), &nw, &meta, why, sizeof why);
    check("VS passthrough compiles", ok);
    check("VS passthrough meta", ok && !meta.error && meta.input_count == 2 &&
          meta.output_count == 2 && meta.semantic_count == 1 &&
          meta.grf_used <= 128 && meta.instruction_count == nw / 4);
    check("VS passthrough instruction words", ok && nw > 0 && (nw % 4) == 0);

    bool found_send = false, found_mul_imm0 = false, found_mul_imm1 = false;
    bool body_payload_copy = false;
    int send_index = -1;
    if (ok) {
        for (uint32_t i = 0; i + 4 <= nw; i += 4) {
            const uint32_t *w = &out[i];
            uint32_t op = iw_op(w);
            if (op == INTELGPU_EU_OP_SEND) {
                check("VS SEND SFID 6", iw_sfid(w) == 6);
                check("VS SEND SIMD8", iw_exec(w) == 3);
                check("VS SEND payload g112", iw_src0_reg(w) == 112);
                uint32_t d = iw_desc(w);
                check("VS SEND EOT/header/VUE/opcode/mlen",
                      (d & 0x80000000u) != 0 && ((d >> 19) & 1u) == 1 &&
                      ((d >> 4) & 0x7FFu) == 1 && (d & 0xFu) == 7 &&
                      ((d >> 25) & 0xFu) == 9);
                check("VS SEND desc = slots2", d == intelgpu_eu_urb_write_desc(2));
                found_send = true;
                send_index = (int)i;
            }
            if (op == INTELGPU_EU_OP_MUL && iw_src1_file(w) == INTELGPU_EU_FILE_IMM) {
                uint32_t imm = w[3];
                if (imm == f2u(vc[0])) found_mul_imm0 = true;
                if (imm == (f2u(vc[1]) ^ 0x80000000u)) found_mul_imm1 = true;
            }
            if (op == INTELGPU_EU_OP_MOV && iw_dst_reg(w) >= 112 && iw_dst_reg(w) < 121 &&
                iw_src0_file(w) == INTELGPU_EU_FILE_GRF) body_payload_copy = true;
        }
        check("VS ends with SEND", found_send && send_index == (int)nw - 4);
        check("VS half-pixel X correction folded", found_mul_imm0);
        check("VS half-pixel Y correction folded", found_mul_imm1);
        check("VS payload copy into g112+", body_payload_copy);
        /* Header copy: MOV g112, g1; POSITION copy: MOV g113..116, <pos>; etc. */
        bool hdr = false, poscopy = false, varcopy = false;
        for (uint32_t i = 0; i + 4 <= nw; i += 4) {
            const uint32_t *w = &out[i];
            if (iw_op(w) == INTELGPU_EU_OP_MOV && iw_src0_file(w) == INTELGPU_EU_FILE_GRF) {
                uint32_t d = iw_dst_reg(w), s = iw_src0_reg(w);
                if (d == 112 && s == 1) hdr = true;
                if (d == 113 && s != 1) poscopy = true;
                if (d == 117) varcopy = true;
            }
        }
        check("VS R1 handle copied to g112", hdr);
        check("VS POSITION copied to g113..", poscopy);
        check("VS varying copied to g117..", varcopy);
    }
}

static void test_ps_shader(void)
{
    sbuf_t b;
    sb_header(&b, true);
    sb_dcl(&b, 0x80000005u | (0u << 16), SMR_INPUT, 0);
    sb_dcl(&b, 0x80000000u, SMR_COLOR, 0);
    sb_def(&b, 0, 0.5f, 0.25f, 0.125f, 1.0f);
    sb_op1(&b, SMO_MOV, SMR_TEMP, 0, 15, SMR_INPUT, 0, SWZ_XYZW, 0);
    sb_op2(&b, SMO_MUL, SMR_TEMP, 0, 15,
           SMR_TEMP, 0, SWZ_XYZW, 0, SMR_CONST, 0, SWZ_XYZW, 0);
    sb_op2(&b, SMO_ADD, SMR_COLOR, 0, 15,
           SMR_TEMP, 0, SWZ_XYZW, 0, SMR_CONST, 0, SWZ_XYZW, 0);
    sb_end(&b);
    gpu3d_stage_t st = sb_stage(&b);
    uint32_t out[512];
    char why[128];
    intelgpu_eu_meta_t meta;
    uint32_t nw = 0;

    bool ok = intelgpu_eu_compile(&st, true, NULL, out, (uint32_t)ARRAY_LEN(out), &nw, &meta, why, sizeof why);
    check("PS compiles", ok);
    check("PS meta", ok && meta.pixel && !meta.error && meta.semantic_count == 1 &&
          meta.constant_rows == 1 && meta.constant_rows_used == 1 &&
          meta.instruction_count == nw / 4);

    if (ok) {
        int pln_count = 0, mul_count = 0, add_count = 0;
        bool pln_delta_ok = true, pln_setup_ok = true;
        bool send_ok = false, add_to_payload = false, zero_payload = false;
        for (uint32_t i = 0; i + 4 <= nw; i += 4) {
            const uint32_t *w = &out[i];
            uint32_t op = iw_op(w);
            if (op == INTELGPU_EU_OP_PLN) {
                pln_count++;
                if (iw_exec(w) != 3 || iw_src1_file(w) != INTELGPU_EU_FILE_GRF ||
                    iw_src0_reg(w) == 0) pln_delta_ok = false;
                /* R2 dense as src1, scalar broadcast src0 from setup g4/g5. */
                uint32_t s1reg = (w[3] >> 5) & 0xFFu;
                uint32_t s1_h = (w[3] >> 16) & 3u, s1_w = (w[3] >> 18) & 7u;
                uint32_t s1_v = (w[3] >> 21) & 0xFu;
                if (s1reg != 2 || s1_h != 1 || s1_w != 3 || s1_v != 4) pln_delta_ok = false;
                if (iw_src0_hstride(w) != 0 || iw_src0_width(w) != 0 ||
                    iw_src0_vstride(w) != 0) pln_delta_ok = false;
                uint32_t sr = iw_src0_reg(w), sub = iw_src0_subreg(w);
                bool good_setup = (sr == 4 && (sub == 0 || sub == 16)) ||
                                  (sr == 5 && (sub == 0 || sub == 16));
                if (!good_setup) pln_setup_ok = false;
            } else if (op == INTELGPU_EU_OP_MUL) {
                mul_count++;
            } else if (op == INTELGPU_EU_OP_ADD) {
                add_count++;
                if (iw_dst_reg(w) >= 112 && iw_dst_reg(w) <= 115) add_to_payload = true;
            } else if (op == INTELGPU_EU_OP_MOV) {
                if (iw_dst_reg(w) >= 112 && iw_dst_reg(w) <= 115 &&
                    iw_src0_file(w) == INTELGPU_EU_FILE_IMM && w[3] == 0) zero_payload = true;
            } else if (op == INTELGPU_EU_OP_SEND) {
                if (i + 4 == nw && iw_sfid(w) == 5 && iw_exec(w) == 3 &&
                    iw_src0_reg(w) == 112 && iw_desc(w) == 0x88031400u &&
                    iw_dst_file(w) == 0) send_ok = true;
            }
        }
        check("PS prolog has 4 PLN(8) for varying", pln_count == 4);
        check("PS PLN uses R2 dense delta and scalar setup", pln_delta_ok && pln_setup_ok);
        check("PS body has MUL/ADD", mul_count >= 4 && add_count >= 4);
        check("PS ADD writes RGBA payload g112..115", add_to_payload);
        check("PS payload zero initialized", zero_payload);
        check("PS ends in RT SEND EOT descriptor 0x88031400", send_ok);
    }
}

static void test_alu_subset(void)
{
    /* DEF, MAD (lowered to MUL+ADD), SUB (ADD with src1 negated), DP4, DP3. */
    sbuf_t b;
    sb_header(&b, false);
    sb_dcl(&b, 0x80000005u, SMR_INPUT, 0);
    sb_dcl(&b, 0x80000000u, SMR_OUTPUT, 0);
    sb_def(&b, 0, 1.0f, 2.0f, 3.0f, 4.0f);
    sb_op3(&b, SMO_MAD, SMR_TEMP, 0, 15,
           SMR_INPUT, 0, SWZ_XYZW, 0, SMR_CONST, 0, SWZ_XYZW, 0,
           SMR_INPUT, 0, SWZ_XYZW, 0);
    sb_op2(&b, SMO_SUB, SMR_TEMP, 0, 15,
           SMR_TEMP, 0, SWZ_XYZW, 0, SMR_INPUT, 0, SWZ_XYZW, 0);
    sb_op2(&b, SMO_DP4, SMR_TEMP, 1, 15,
           SMR_TEMP, 0, SWZ_XYZW, 0, SMR_CONST, 0, SWZ_XYZW, 0);
    sb_op2(&b, SMO_DP3, SMR_TEMP, 2, 15,
           SMR_TEMP, 0, SWZ_XYZW, 0, SMR_CONST, 0, SWZ_XYZW, 0);
    sb_op2(&b, SMO_ADD, SMR_OUTPUT, 0, 15,
           SMR_TEMP, 1, SWZ_XYZW, 0, SMR_TEMP, 2, SWZ_XYZW, 0);
    sb_end(&b);
    gpu3d_stage_t st = sb_stage(&b);
    uint32_t out[512];
    char why[128];
    intelgpu_eu_meta_t meta;
    uint32_t nw = 0;
    bool ok = intelgpu_eu_compile(&st, false, NULL, out, (uint32_t)ARRAY_LEN(out),
                                  &nw, &meta, why, sizeof why);
    check("VS ALU subset compiles", ok);
    check("VS ALU subset meta", ok && meta.constant_rows == 1 &&
          meta.constant_rows_used == 1 && meta.output_count == 1);
    int muls = 0;
    bool sub_found = false, send_ok = false;
    if (ok) {
        for (uint32_t i = 0; i + 4 <= nw; i += 4) {
            const uint32_t *w = &out[i];
            uint32_t op = iw_op(w);
            if (op == INTELGPU_EU_OP_MUL) muls++;
            if (op == INTELGPU_EU_OP_ADD) {
                /* src1 negate bit is bit 14 of dword3. */
                if ((w[3] >> 14) & 1u) sub_found = true;
            }
            if (op == INTELGPU_EU_OP_SEND) {
                if (i + 4 == nw && iw_sfid(w) == 6 &&
                    iw_desc(w) == intelgpu_eu_urb_write_desc(1)) send_ok = true;
            }
        }
        check("MAD/DP lowered to MUL/ADD", muls >= 4 + 4 + 3);
        check("SUB lowered with src1 negate", sub_found);
        check("VS ALU subset ends in URB SEND slots=1", send_ok);
    }
}

static void build_tex_stage(sbuf_t *b, int op, uint32_t sampler_swz, uint32_t tex_ctl)
{
    sb_header(b, true);
    sb_dcl(b, 0x80000005u | (0u << 16), SMR_INPUT, 0);
    sb_dcl(b, 0x80000000u, SMR_COLOR, 0);
    sb_dcl(b, 0x90000000u, SMR_SAMPLER, 0);
    sb_put(b, ((uint32_t)op & 0xFFFFu) | (3u << 24) | tex_ctl);
    sb_put(b, sb_dst(SMR_TEMP, 0, 15, 0));
    sb_put(b, sb_src(SMR_INPUT, 0, SWZ_XYZW, 0));
    sb_put(b, sb_src(SMR_SAMPLER, 0, sampler_swz, 0));
    sb_op1(b, SMO_MOV, SMR_COLOR, 0, 15, SMR_TEMP, 0, SWZ_XYZW, 0);
    sb_end(b);
}

static void test_texture_sampling(void)
{
    sbuf_t b;
    uint32_t out[512];
    char why[128];
    intelgpu_eu_meta_t meta;
    uint32_t nw = 0;

    build_tex_stage(&b, SMO_TEX, SWZ_XYZW, 0);
    gpu3d_stage_t st = sb_stage(&b);
    bool ok = intelgpu_eu_compile(&st, true, NULL, out, (uint32_t)ARRAY_LEN(out), &nw, &meta, why, sizeof why);
    check("SM3 TEX compiles", ok && !meta.error && meta.sampler_count == 1 && meta.max_sampler == 1);
    bool tex_send = false, payload_copy = false, resp_copy = false;
    uint32_t payload_grf = 0, resp_grf = 0;
    if (ok) {
        for (uint32_t i = 0; i + 4 <= nw; i += 4) {
            const uint32_t *w = &out[i];
            if (iw_op(w) == INTELGPU_EU_OP_SEND && iw_sfid(w) == 2 &&
                iw_exec(w) == 3 && iw_desc(w) == 0x04420001u &&
                (iw_dst_reg(w) & 3u) == 0 && iw_dst_reg(w) < 112 &&
                iw_src0_reg(w) < 112) {
                tex_send = true;
                resp_grf = iw_dst_reg(w);
                payload_grf = iw_src0_reg(w);
            }
        }
        if (tex_send) {
            for (uint32_t i = 0; i + 4 <= nw; i += 4) {
                const uint32_t *w = &out[i];
                if (iw_op(w) == INTELGPU_EU_OP_MOV && iw_src0_file(w) == INTELGPU_EU_FILE_GRF) {
                    if (iw_dst_reg(w) >= payload_grf && iw_dst_reg(w) < payload_grf + 2)
                        payload_copy = true;
                    if (iw_dst_reg(w) < 112 &&
                        !(iw_dst_reg(w) >= resp_grf && iw_dst_reg(w) < resp_grf + 4) &&
                        iw_src0_reg(w) >= resp_grf && iw_src0_reg(w) < resp_grf + 4)
                        resp_copy = true;
                }
            }
        }
    }
    check("TEX emits sampler SEND (SFID 2, BTI 1, SIMD8, mlen 2/rlen 4)",
          tex_send && payload_grf + 2 <= resp_grf && resp_grf + 4 <= 112);
    check("TEX builds U/V payload and copies response components", payload_copy && resp_copy);

    build_tex_stage(&b, SMO_TEXL, SWZ_XYZW, 0);
    st = sb_stage(&b);
    ok = intelgpu_eu_compile(&st, true, NULL, out, (uint32_t)ARRAY_LEN(out), &nw, &meta, why, sizeof why);
    check("SM3 TEXL compiles", ok && !meta.error && meta.sampler_count == 1 && meta.max_sampler == 1);
    bool texl_send = false;
    if (ok) {
        for (uint32_t i = 0; i + 4 <= nw; i += 4) {
            const uint32_t *w = &out[i];
            if (iw_op(w) == INTELGPU_EU_OP_SEND && iw_sfid(w) == 2 &&
                iw_desc(w) == 0x06422001u && iw_exec(w) == 3) texl_send = true;
        }
    }
    check("TEXL emits SAMPLE_LOD descriptor (mlen 3, msg type 2)", texl_send);
    bool lod_order = false;
    uint32_t lod_src[3] = { 0, 0, 0 };
    if (ok) {
        for (uint32_t i = 0; i + 4 <= nw; i += 4) {
            const uint32_t *w = &out[i];
            if (iw_op(w) == INTELGPU_EU_OP_SEND && iw_sfid(w) == 2 && iw_desc(w) == 0x06422001u) {
                uint32_t pg = iw_src0_reg(w);
                bool seen[3] = { false, false, false };
                for (uint32_t k = 0; k + 4 <= nw; k += 4) {
                    const uint32_t *m = &out[k];
                    if (iw_op(m) != INTELGPU_EU_OP_MOV || iw_src0_file(m) != INTELGPU_EU_FILE_GRF)
                        continue;
                    uint32_t dr = iw_dst_reg(m);
                    if (dr >= pg && dr < pg + 3) {
                        lod_src[dr - pg] = iw_src0_reg(m);
                        seen[dr - pg] = true;
                    }
                }
                /* SAMPLE_L payload order is [LOD, U, V]; with XYZW input,
                 * LOD is the w component (base+3), U base+0, V base+1. */
                lod_order = seen[0] && seen[1] && seen[2] &&
                            lod_src[0] == lod_src[2] + 2u &&
                            lod_src[1] == lod_src[2] - 1u;
            }
        }
    }
    check("TEXL payload order is LOD(w), U(x), V(y)", lod_order);
    check("sampler descriptor fields",
          intelgpu_eu_sampler_desc(1, 0, false) == 0x04420001u &&
          intelgpu_eu_sampler_desc(2, 1, false) == 0x04420102u &&
          intelgpu_eu_sampler_desc(2, 1, true) == 0x06422102u);

    /* Unused declared samplers do not inflate metadata. */
    sb_header(&b, true);
    sb_dcl(&b, 0x80000005u, SMR_INPUT, 0);
    sb_dcl(&b, 0x80000000u, SMR_COLOR, 0);
    sb_dcl(&b, 0x90000000u, SMR_SAMPLER, 0);
    sb_dcl(&b, 0x90000000u, SMR_SAMPLER, 1);
    sb_ins(&b, SMO_TEX, 3);
    sb_put(&b, sb_dst(SMR_TEMP, 0, 15, 0));
    sb_put(&b, sb_src(SMR_INPUT, 0, SWZ_XYZW, 0));
    sb_put(&b, sb_src(SMR_SAMPLER, 0, SWZ_XYZW, 0));
    sb_op1(&b, SMO_MOV, SMR_COLOR, 0, 15, SMR_TEMP, 0, SWZ_XYZW, 0);
    sb_end(&b);
    st = sb_stage(&b);
    ok = intelgpu_eu_compile(&st, true, NULL, out, (uint32_t)ARRAY_LEN(out), &nw, &meta, why, sizeof why);
    check("unused sampler DCL excluded from metadata",
          ok && meta.sampler_count == 1 && meta.max_sampler == 1);

    /* Using sampler slot 1 reports max_sampler 2. */
    sb_header(&b, true);
    sb_dcl(&b, 0x80000005u, SMR_INPUT, 0);
    sb_dcl(&b, 0x80000000u, SMR_COLOR, 0);
    sb_dcl(&b, 0x90000000u, SMR_SAMPLER, 0);
    sb_dcl(&b, 0x90000000u, SMR_SAMPLER, 1);
    sb_ins(&b, SMO_TEX, 3);
    sb_put(&b, sb_dst(SMR_TEMP, 0, 15, 0));
    sb_put(&b, sb_src(SMR_INPUT, 0, SWZ_XYZW, 0));
    sb_put(&b, sb_src(SMR_SAMPLER, 1, SWZ_XYZW, 0));
    sb_op1(&b, SMO_MOV, SMR_COLOR, 0, 15, SMR_TEMP, 0, SWZ_XYZW, 0);
    sb_end(&b);
    st = sb_stage(&b);
    ok = intelgpu_eu_compile(&st, true, NULL, out, (uint32_t)ARRAY_LEN(out), &nw, &meta, why, sizeof why);
    bool slot1_send = false;
    if (ok) {
        for (uint32_t i = 0; i + 4 <= nw; i += 4)
            if (iw_op(&out[i]) == INTELGPU_EU_OP_SEND && iw_sfid(&out[i]) == 2 &&
                iw_desc(&out[i]) == 0x04420102u) slot1_send = true;
    }
    check("sampler slot 1 uses BTI 2 / sampler index 1",
          ok && meta.sampler_count == 1 && meta.max_sampler == 2 && slot1_send);

    /* Rejections: project/bias control bits, wrong sampler type, undeclared
     * sampler and non-identity sampler swizzle must not touch output. */
    build_tex_stage(&b, SMO_TEX, SWZ_XYZW, 1u << 16);
    st = sb_stage(&b);
    check("TEX project control rejected",
          !intelgpu_eu_compile(&st, true, NULL, out, (uint32_t)ARRAY_LEN(out), &nw, &meta, why, sizeof why));

    sb_header(&b, true);
    sb_dcl(&b, 0x80000005u, SMR_INPUT, 0);
    sb_dcl(&b, 0x80000000u, SMR_COLOR, 0);
    sb_dcl(&b, 0x98000000u, SMR_SAMPLER, 0);   /* 3D sampler type */
    sb_ins(&b, SMO_TEX, 3);
    sb_put(&b, sb_dst(SMR_TEMP, 0, 15, 0));
    sb_put(&b, sb_src(SMR_INPUT, 0, SWZ_XYZW, 0));
    sb_put(&b, sb_src(SMR_SAMPLER, 0, SWZ_XYZW, 0));
    sb_end(&b);
    st = sb_stage(&b);
    check("non-2D sampler DCL rejected",
          !intelgpu_eu_compile(&st, true, NULL, out, (uint32_t)ARRAY_LEN(out), &nw, &meta, why, sizeof why));

    build_tex_stage(&b, SMO_TEX, 0x00u, 0);
    st = sb_stage(&b);
    check("non-identity sampler swizzle rejected",
          !intelgpu_eu_compile(&st, true, NULL, out, (uint32_t)ARRAY_LEN(out), &nw, &meta, why, sizeof why));

    /* Undeclared sampler slot: no DCL sampler. */
    sb_header(&b, true);
    sb_dcl(&b, 0x80000005u, SMR_INPUT, 0);
    sb_dcl(&b, 0x80000000u, SMR_COLOR, 0);
    sb_ins(&b, SMO_TEX, 3);
    sb_put(&b, sb_dst(SMR_TEMP, 0, 15, 0));
    sb_put(&b, sb_src(SMR_INPUT, 0, SWZ_XYZW, 0));
    sb_put(&b, sb_src(SMR_SAMPLER, 0, SWZ_XYZW, 0));
    sb_end(&b);
    st = sb_stage(&b);
    check("undeclared sampler slot rejected",
          !intelgpu_eu_compile(&st, true, NULL, out, (uint32_t)ARRAY_LEN(out), &nw, &meta, why, sizeof why));
}

static void test_unsupported_and_limits(void)
{
    sbuf_t b;
    uint32_t out[128];
    char why[128];
    intelgpu_eu_meta_t meta;
    uint32_t nw = 0;
    for (uint32_t i = 0; i < ARRAY_LEN(out); i++) out[i] = 0xDEADBEEFu;

    /* Flow control token (IFC) must be rejected without writing output. */
    sb_header(&b, true);
    sb_ins(&b, SMO_IFC, 2);
    sb_put(&b, sb_src(SMR_TEMP, 0, SWZ_XYZW, 0));
    sb_put(&b, sb_src(SMR_TEMP, 0, SWZ_XYZW, 0));
    sb_end(&b);
    gpu3d_stage_t st = sb_stage(&b);
    bool ok = intelgpu_eu_compile(&st, true, NULL, out, (uint32_t)ARRAY_LEN(out), &nw, &meta, why, sizeof why);
    check("SM3 flow control rejected", !ok && meta.error && why[0] != 0);
    bool untouched = true;
    for (uint32_t i = 0; i < ARRAY_LEN(out); i++) if (out[i] != 0xDEADBEEFu) untouched = false;
    check("flow control leaves output untouched", untouched);

    /* Small capacity fails cleanly and leaves the buffer untouched. */
    sb_header(&b, false);
    sb_dcl(&b, 0x80000000u, SMR_OUTPUT, 0);
    sb_dcl(&b, 0x80000005u, SMR_INPUT, 0);
    sb_op1(&b, SMO_MOV, SMR_OUTPUT, 0, 15, SMR_INPUT, 0, SWZ_XYZW, 0);
    sb_end(&b);
    st = sb_stage(&b);
    for (uint32_t i = 0; i < ARRAY_LEN(out); i++) out[i] = 0xCAFEBABEu;
    ok = intelgpu_eu_compile(&st, false, NULL, out, 4, &nw, &meta, why, sizeof why);
    check("capacity limit rejected", !ok && meta.error && why[0] != 0);
    untouched = true;
    for (uint32_t i = 0; i < ARRAY_LEN(out); i++) if (out[i] != 0xCAFEBABEu) untouched = false;
    check("capacity failure leaves output untouched", untouched);

    /* Malformed header. */
    sb_header(&b, false);
    b.w[0] = 0x12345678u;
    sb_end(&b);
    st = sb_stage(&b);
    check("malformed header rejected",
          !intelgpu_eu_compile(&st, false, NULL, out, (uint32_t)ARRAY_LEN(out), &nw, &meta, why, sizeof why));

    /* Truncated token. */
    sb_header(&b, false);
    sb_ins(&b, SMO_MOV, 2);          /* expects dst + src */
    sb_put(&b, sb_dst(SMR_TEMP, 0, 15, 0));
    sb_end(&b);
    st = sb_stage(&b);
    check("truncated token rejected",
          !intelgpu_eu_compile(&st, false, NULL, out, (uint32_t)ARRAY_LEN(out), &nw, &meta, why, sizeof why));

    /* Unknown opcode. */
    sb_header(&b, true);
    sb_ins(&b, 77, 0);
    sb_end(&b);
    st = sb_stage(&b);
    check("unknown token rejected",
          !intelgpu_eu_compile(&st, true, NULL, out, (uint32_t)ARRAY_LEN(out), &nw, &meta, why, sizeof why));

    /* Non-contiguous destination writemask. */
    sb_header(&b, false);
    sb_dcl(&b, 0x80000000u, SMR_OUTPUT, 0);
    sb_dcl(&b, 0x80000005u, SMR_INPUT, 0);
    sb_ins(&b, SMO_MOV, 2);
    sb_put(&b, sb_dst(SMR_OUTPUT, 0, 5, 0)); /* x and z with y hole */
    sb_put(&b, sb_src(SMR_INPUT, 0, SWZ_XYZW, 0));
    sb_end(&b);
    st = sb_stage(&b);
    check("non-contiguous mask rejected",
          !intelgpu_eu_compile(&st, false, NULL, out, (uint32_t)ARRAY_LEN(out), &nw, &meta, why, sizeof why));

    /* Unknown constant row. */
    sb_header(&b, true);
    sb_op1(&b, SMO_MOV, SMR_COLOR, 0, 15, SMR_CONST, 5, SWZ_XYZW, 0);
    sb_end(&b);
    st = sb_stage(&b);
    check("unknown constant row rejected",
          !intelgpu_eu_compile(&st, true, NULL, out, (uint32_t)ARRAY_LEN(out), &nw, &meta, why, sizeof why));

    /* Too many vertex output slots for g112..g127 EOT payload. */
    sb_header(&b, false);
    sb_dcl(&b, 0x80000000u, SMR_OUTPUT, 0);
    sb_dcl(&b, 0x80000005u | (0u << 16), SMR_OUTPUT, 1);
    sb_dcl(&b, 0x80000005u | (1u << 16), SMR_OUTPUT, 2);
    sb_dcl(&b, 0x80000005u | (2u << 16), SMR_OUTPUT, 3);
    sb_dcl(&b, 0x80000005u, SMR_INPUT, 0);
    sb_op1(&b, SMO_MOV, SMR_OUTPUT, 0, 15, SMR_INPUT, 0, SWZ_XYZW, 0);
    sb_op1(&b, SMO_MOV, SMR_OUTPUT, 1, 15, SMR_INPUT, 0, SWZ_XYZW, 0);
    sb_op1(&b, SMO_MOV, SMR_OUTPUT, 2, 15, SMR_INPUT, 0, SWZ_XYZW, 0);
    sb_op1(&b, SMO_MOV, SMR_OUTPUT, 3, 15, SMR_INPUT, 0, SWZ_XYZW, 0);
    sb_end(&b);
    st = sb_stage(&b);
    check("vertex EOT payload budget rejected",
          !intelgpu_eu_compile(&st, false, NULL, out, (uint32_t)ARRAY_LEN(out), &nw, &meta, why, sizeof why));

    /* Too many pixel shader temps for the body GRF budget. */
    sb_header(&b, true);
    sb_dcl(&b, 0x80000005u | (0u << 16), SMR_INPUT, 0);
    for (int i = 0; i < 28; i++)
        sb_op1(&b, SMO_MOV, SMR_TEMP, i, 15, SMR_INPUT, 0, SWZ_XYZW, 0);
    sb_end(&b);
    st = sb_stage(&b);
    check("pixel temp GRF budget rejected",
          !intelgpu_eu_compile(&st, true, NULL, out, (uint32_t)ARRAY_LEN(out), &nw, &meta, why, sizeof why));

    /* NULL stage. */
    check("null stage rejected",
          !intelgpu_eu_compile(NULL, false, NULL, out, (uint32_t)ARRAY_LEN(out), &nw, &meta, why, sizeof why));
}

int main(void)
{
    test_encoder();
    test_vs_passthrough();
    test_alu_subset();
    test_ps_shader();
    test_texture_sampling();
    test_unsupported_and_limits();
    printf("intelgpu EU tests: %d checks, %d failures\n", checks, failures);
    return failures ? 1 : 0;
}
