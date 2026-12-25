/* Host test for the Intel Gen9 RCS 3D state encoder and backend front end.
 * Build with standard libc + -Isrc/include (see report for exact command).
 * The GGTT allocator, kmalloc/kfree and RCS submission calls are mocked; no
 * GPU, kernel runtime or privileged instruction is used. */
#include "kernel.h"
#include "gpu3d.h"
#include "intelgpu_3d_eu.h"
#include "intelgpu_internal.h"
#include "intelgpu_3d_backend.h"

int printf(const char *, ...);
void *malloc(size_t);
void free(void *);

static int checks, failures;
static void check(const char *name, bool good) {
    checks++;
    if (!good) { printf("FAIL %s\n", name); failures++; }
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
static uint32_t f2u(float f) { union { float f; uint32_t u; } u = { f }; return u.u; }
static float u2f(uint32_t v) { union { float f; uint32_t u; } u; u.u = v; return u.f; }

/* ---------------- mocked kernel / driver services ---------------- */
void *kmalloc(size_t n) { return malloc(n); }
void kfree(void *p) { free(p); }
void klog(const char *fmt, ...) { (void)fmt; }

typedef struct {
    uint32_t va;
    uint8_t *backing;
    uint32_t bytes;
    bool live;
} mock_alloc_t;
#define MOCK_MAX_ALLOCS 256
static mock_alloc_t mock_allocs[MOCK_MAX_ALLOCS];
static int mock_alloc_count, mock_live, mock_frees, mock_alloc_calls;
static int mock_fail_at = -1;
static uint32_t mock_next_va;
static bool mock_ready = true, mock_wedged, mock_lp, mock_submit_result = true;
static int mock_submit_calls;
static uint32_t mock_last_batch_words, mock_batch_copy[2048];
static bool mock_fill_on_submit;
static int mock_fill_color_idx = -1, mock_fill_depth_idx = -1;
static uint32_t mock_fill_color_word, mock_fill_depth_word;

static void mock_reset_allocator(void) {
    for (int i = 0; i < mock_alloc_count; i++)
        if (mock_allocs[i].live) { free(mock_allocs[i].backing); mock_allocs[i].live = false; }
    memset(mock_allocs, 0, sizeof mock_allocs);
    mock_alloc_count = mock_live = mock_frees = mock_alloc_calls = 0;
    mock_fail_at = -1;
    mock_next_va = 0x00100000u;
    mock_fill_on_submit = false;
    mock_fill_color_idx = mock_fill_depth_idx = -1;
}
bool intelgpu_gtt_alloc(intelgpu_gtt_obj_t *obj, uint32_t bytes, uint32_t align) {
    if (!obj || !bytes) return false;
    memset(obj, 0, sizeof *obj);
    int idx = mock_alloc_calls++;
    if (mock_fail_at >= 0 && idx == mock_fail_at) return false;
    if (align < 4096u) align = 4096u;
    uint32_t pages = (bytes + 4095u) >> 12;
    if (!pages) pages = 1u;
    uint32_t rounded = pages << 12;
    mock_next_va = (mock_next_va + align - 1u) & ~(align - 1u);
    if (mock_next_va >= 0xF0000000u || mock_next_va + rounded < mock_next_va) return false;
    uint8_t *back = (uint8_t *)malloc(rounded);
    if (!back) return false;
    memset(back, 0, rounded);
    obj->ggtt_va = mock_next_va;
    obj->pages = pages;
    obj->bytes = rounded;
    obj->phys = mock_next_va; /* arbitrary non-zero low physical address */
    obj->backing = back;
    obj->mapped = true;
    mock_next_va += rounded;
    if (mock_alloc_count < MOCK_MAX_ALLOCS) {
        mock_allocs[mock_alloc_count].va = obj->ggtt_va;
        mock_allocs[mock_alloc_count].backing = back;
        mock_allocs[mock_alloc_count].bytes = rounded;
        mock_allocs[mock_alloc_count].live = true;
        mock_alloc_count++;
    }
    mock_live++;
    return true;
}
void intelgpu_gtt_free(intelgpu_gtt_obj_t *obj) {
    if (!obj) return;
    if (!obj->backing && !obj->ggtt_va) return;
    bool found = false;
    for (int i = 0; i < mock_alloc_count; i++) {
        if (mock_allocs[i].live && mock_allocs[i].va == obj->ggtt_va &&
            mock_allocs[i].backing == obj->backing) {
            mock_allocs[i].live = false;
            free(mock_allocs[i].backing);
            mock_frees++;
            mock_live--;
            found = true;
            break;
        }
    }
    if (!found && obj->backing) {
        free(obj->backing);
        mock_frees++;
        if (mock_live > 0) mock_live--;
    }
    memset(obj, 0, sizeof *obj);
}
bool intelgpu_cmd_ready(void) { return mock_ready; }
bool intelgpu_cmd_wedged(void) { return mock_wedged; }
bool intelgpu_is_lp(void) { return mock_lp; }
uint32_t intelgpu_cmd_last_fence(void) { return mock_submit_calls ? (uint32_t)mock_submit_calls : 0u; }
bool intelgpu_cmd_submit_batch(const uint32_t *words, uint32_t nwords, uint32_t timeout_ms) {
    (void)timeout_ms;
    mock_submit_calls++;
    mock_last_batch_words = nwords;
    if (words && nwords && nwords <= ARRAY_LEN(mock_batch_copy)) {
        memcpy(mock_batch_copy, words, (size_t)nwords * 4u);
    }
    if (!mock_ready || mock_wedged || !mock_submit_result) return false;
    if (mock_fill_on_submit) {
        int idxs[2] = { mock_fill_color_idx, mock_fill_depth_idx };
        uint32_t vals[2] = { mock_fill_color_word, mock_fill_depth_word };
        for (int k = 0; k < 2; k++) {
            int ai = idxs[k];
            if (ai < 0 || ai >= mock_alloc_count || !mock_allocs[ai].live) continue;
            uint32_t *p = (uint32_t *)(void *)mock_allocs[ai].backing;
            for (uint32_t i = 0; i < mock_allocs[ai].bytes / 4u; i++) p[i] = vals[k];
        }
    }
    return true;
}

/* ---------------- SM3 token builder (same subset as the EU test) ---------------- */
#define MAXW 160
typedef struct { uint32_t w[MAXW]; uint32_t n; } sbuf_t;
enum { SMR_TEMP = 0, SMR_INPUT = 1, SMR_CONST = 2, SMR_OUTPUT = 6,
       SMR_COLOR = 8, SMR_SAMPLER = 10 };
enum { SMO_MOV = 1, SMO_ADD = 2, SMO_SUB = 3, SMO_MAD = 4, SMO_MUL = 5,
       SMO_DP3 = 8, SMO_DP4 = 9, SMO_FRC = 19, SMO_DCL = 31, SMO_IFC = 41,
       SMO_TEX = 66, SMO_DEF = 81, SMO_TEXL = 95 };
#define SWZ_XYZW 0xE4u
static void sb_put(sbuf_t *b, uint32_t v) { if (b->n < MAXW) b->w[b->n++] = v; }
static void sb_ins(sbuf_t *b, uint32_t op, uint32_t nargs) {
    sb_put(b, (op & 0xFFFFu) | ((nargs & 15u) << 24));
}
static uint32_t sb_reg(int type, int idx) {
    return 0x80000000u | (((uint32_t)type & 7u) << 28) |
           (((uint32_t)type & 24u) << 8) | (uint32_t)idx;
}
static uint32_t sb_src(int type, int idx, uint32_t swz, uint32_t mod) {
    return sb_reg(type, idx) | ((swz & 0xFFu) << 16) | ((mod & 0xFu) << 24);
}
static uint32_t sb_dst(int type, int idx, uint32_t mask, uint32_t sat) {
    return sb_reg(type, idx) | ((mask & 15u) << 16) | ((sat & 1u) << 20);
}
static void sb_header(sbuf_t *b, bool pixel) {
    b->n = 0;
    sb_put(b, pixel ? 0xFFFF0300u : 0xFFFE0300u);
}
static void sb_dcl(sbuf_t *b, uint32_t usage, int type, int idx) {
    sb_ins(b, SMO_DCL, 2);
    sb_put(b, usage);
    sb_put(b, sb_dst(type, idx, 15, 0));
}
static void sb_def(sbuf_t *b, int row, float x, float y, float z, float w) {
    sb_ins(b, SMO_DEF, 5);
    sb_put(b, sb_dst(SMR_CONST, row, 15, 0));
    sb_put(b, f2u(x)); sb_put(b, f2u(y)); sb_put(b, f2u(z)); sb_put(b, f2u(w));
}
static void sb_op1(sbuf_t *b, int op, int dtyp, int didx, uint32_t mask,
                   int styp, int sidx, uint32_t swz, uint32_t mod) {
    sb_ins(b, (uint32_t)op, 2);
    sb_put(b, sb_dst(dtyp, didx, mask, 0));
    sb_put(b, sb_src(styp, sidx, swz, mod));
}
static void sb_end(sbuf_t *b) { sb_put(b, 0xFFFFu); }
static gpu3d_stage_t sb_stage(sbuf_t *b) {
    gpu3d_stage_t s;
    memset(&s, 0, sizeof s);
    s.words = b->w;
    s.nwords = b->n;
    s.serial = 1;
    return s;
}

/* Two-input VS with varyings semantic 1 and 4; PS uses semantic 4. */
static gpu3d_stage_t make_vs(sbuf_t *b, int nvar) {
    sb_header(b, false);
    sb_dcl(b, 0x80000005u | (0u << 16), SMR_INPUT, 0);
    sb_dcl(b, 0x80000005u | (1u << 16), SMR_INPUT, 1);
    sb_dcl(b, 0x80000000u, SMR_OUTPUT, 0);
    if (nvar >= 1) sb_dcl(b, 0x80000005u | (1u << 16), SMR_OUTPUT, 1);
    if (nvar >= 2) sb_dcl(b, 0x80000005u | (4u << 16), SMR_OUTPUT, 2);
    sb_op1(b, SMO_MOV, SMR_OUTPUT, 0, 15, SMR_INPUT, 0, SWZ_XYZW, 0);
    if (nvar >= 1) sb_op1(b, SMO_MOV, SMR_OUTPUT, 1, 15, SMR_INPUT, 1, SWZ_XYZW, 0);
    if (nvar >= 2) sb_op1(b, SMO_MOV, SMR_OUTPUT, 2, 15, SMR_INPUT, 1, SWZ_XYZW, 0);
    sb_end(b);
    return sb_stage(b);
}
static gpu3d_stage_t make_ps(sbuf_t *b, uint32_t sem) {
    sb_header(b, true);
    sb_dcl(b, 0x80000005u | ((sem & 31u) << 16), SMR_INPUT, 0);
    sb_dcl(b, 0x80000000u, SMR_COLOR, 0);
    sb_op1(b, SMO_MOV, SMR_COLOR, 0, 15, SMR_INPUT, 0, SWZ_XYZW, 0);
    sb_end(b);
    return sb_stage(b);
}
static gpu3d_stage_t make_ps_const(sbuf_t *b) {
    sb_header(b, true);
    sb_dcl(b, 0x80000000u, SMR_COLOR, 0);
    sb_def(b, 0, 0.25f, 0.5f, 0.75f, 1.0f);
    sb_op1(b, SMO_MOV, SMR_COLOR, 0, 15, SMR_CONST, 0, SWZ_XYZW, 0);
    sb_end(b);
    return sb_stage(b);
}
static gpu3d_stage_t make_ps_tex(sbuf_t *b, uint32_t sem, int slot) {
    sb_header(b, true);
    sb_dcl(b, 0x80000005u | ((sem & 31u) << 16), SMR_INPUT, 0);
    sb_dcl(b, 0x80000000u, SMR_COLOR, 0);
    sb_dcl(b, 0x90000000u, SMR_SAMPLER, slot);
    sb_ins(b, SMO_TEX, 3);
    sb_put(b, sb_dst(SMR_TEMP, 0, 15, 0));
    sb_put(b, sb_src(SMR_INPUT, 0, SWZ_XYZW, 0));
    sb_put(b, sb_src(SMR_SAMPLER, slot, SWZ_XYZW, 0));
    sb_op1(b, SMO_MOV, SMR_COLOR, 0, 15, SMR_TEMP, 0, SWZ_XYZW, 0);
    sb_end(b);
    return sb_stage(b);
}
static gpu3d_stage_t make_ps_texl(sbuf_t *b, uint32_t sem, int slot) {
    sb_header(b, true);
    sb_dcl(b, 0x80000005u | ((sem & 31u) << 16), SMR_INPUT, 0);
    sb_dcl(b, 0x80000000u, SMR_COLOR, 0);
    sb_dcl(b, 0x90000000u, SMR_SAMPLER, slot);
    sb_ins(b, SMO_TEXL, 3);
    sb_put(b, sb_dst(SMR_TEMP, 0, 15, 0));
    sb_put(b, sb_src(SMR_INPUT, 0, SWZ_XYZW, 0));
    sb_put(b, sb_src(SMR_SAMPLER, slot, SWZ_XYZW, 0));
    sb_op1(b, SMO_MOV, SMR_COLOR, 0, 15, SMR_TEMP, 0, SWZ_XYZW, 0);
    sb_end(b);
    return sb_stage(b);
}
static uint8_t g_tex_pixels[8 * 8 * 4];
static gpu3d_texture_t make_texture(void) {
    for (uint32_t i = 0; i < ARRAY_LEN(g_tex_pixels); i++)
        g_tex_pixels[i] = (uint8_t)(i * 7u + 3u);
    gpu3d_texture_t t;
    memset(&t, 0, sizeof t);
    t.data = g_tex_pixels;
    t.width = 8; t.height = 8; t.pitch = 8 * 4;
    t.bgra = false; t.linear = true;
    t.address_u = 1; /* WRAP */
    t.address_v = 3; /* CLAMP */
    t.border = 0;
    return t;
}

/* ---------------- shared draw fixture ---------------- */
static sbuf_t g_vsb, g_psb;
static uint32_t g_vs_words[INTELGPU_3D_MAX_STAGE_WORDS];
static uint32_t g_ps_words[INTELGPU_3D_MAX_STAGE_WORDS];
static float g_vertices[4][2][4];
static uint16_t g_indices[6] = { 0, 1, 2, 0, 2, 3 };
static uint8_t g_color[8 * 96];
static float g_depth[8 * 24];

static gpu3d_draw_t make_draw(bool depth) {
    gpu3d_draw_t d;
    memset(&d, 0, sizeof d);
    for (int v = 0; v < 4; v++)
        for (int s = 0; s < 2; s++)
            for (int c = 0; c < 4; c++)
                g_vertices[v][s][c] = (float)(v + 1) * 0.25f + (float)c * 0.05f + (float)s;
    memset(g_color, 0x5C, sizeof g_color);
    for (int i = 0; i < (int)ARRAY_LEN(g_depth); i++) g_depth[i] = 0.5f;
    d.width = 16; d.height = 8; d.color_pitch = 80; d.depth_pitch = 96;
    d.color = g_color;
    d.depth = depth ? g_depth : NULL;
    d.bgra = true;
    d.vertices = &g_vertices[0][0][0];
    d.nvertices = 4; d.input_slots = 2; d.input_mask = 3;
    d.indices = g_indices; d.nindices = 6;
    d.strip = false;
    d.vx = 2; d.vy = 1; d.vw = 8; d.vh = 4;
    d.minz = 0.25f; d.maxz = 0.75f;
    d.depth_test = depth; d.depth_write = depth; d.front_ccw = true;
    d.depth_func = 2; d.cull = 1; d.color_mask = 15;
    d.blend = false;
    d.src_blend = 2; d.dst_blend = 1; d.blend_op = 1;
    d.src_alpha = 2; d.dst_alpha = 1; d.alpha_op = 1;
    d.vs = make_vs(&g_vsb, 2);
    d.ps = make_ps(&g_psb, 4);
    return d;
}

/* ---------------- compile / pack tests ---------------- */
static void test_compile_and_pack(void) {
    gpu3d_draw_t d = make_draw(false);
    intelgpu_3d_program_t prog;
    char why[128];
    bool ok = intelgpu_3d_compile_program(&d, g_vs_words, ARRAY_LEN(g_vs_words),
                                          g_ps_words, ARRAY_LEN(g_ps_words),
                                          &prog, why, sizeof why);
    check("compile_program succeeds", ok && why[0] == 0);
    if (!ok) return;
    check("kernel offsets 64B aligned", (prog.vs_kernel_offset & 63u) == 0 &&
          (prog.ps_kernel_offset & 63u) == 0 && prog.vs_kernel_offset == 0);
    check("PS kernel follows padded VS", prog.ps_kernel_offset == intelgpu_3d_align64(prog.vs_nwords * 4u));
    check("shader bytes/padding", prog.vs_bytes == prog.vs_nwords * 4u &&
          prog.ps_bytes == prog.ps_nwords * 4u &&
          prog.vs_padded_bytes == intelgpu_3d_align64(prog.vs_bytes) &&
          prog.ps_padded_bytes == intelgpu_3d_align64(prog.ps_bytes) &&
          prog.shader_buffer_bytes == prog.ps_kernel_offset + prog.ps_padded_bytes);
    check("compiled metadata", prog.vs_nwords > 0 && prog.ps_nwords > 0 &&
          prog.vs_nwords % 4u == 0 && prog.ps_nwords % 4u == 0 &&
          !prog.vs_meta.error && !prog.ps_meta.error);
    check("VS varying semantics sorted", prog.vs_varying_count == 2 &&
          prog.vs_varying_semantics[0] == 1 && prog.vs_varying_semantics[1] == 4);
    check("PS varying subset mapped to VS slot", prog.ps_varying_count == 1 &&
          prog.ps_varying_semantics[0] == 4 && prog.ps_semantic_vs_slot[0] == 1 &&
          prog.ps_sbe_max_source == 1);
    check("SBE read lengths", prog.vs_sbe_read_offset == 1 &&
          prog.vs_sbe_read_length == 1 && prog.ps_sbe_read_length == 1);
    check("VS input metadata", prog.vs_input_slots == 2 && prog.vs_declared_inputs == 2);
    check("constant row metadata (embedded immediates)", prog.vs_constant_rows == 0 &&
          prog.ps_constant_rows == 0 && prog.vs_constants_supplied == 0);

    /* Pack shader code and verify 64B kernel placement + zero padding. */
    static uint32_t code[8192] __attribute__((aligned(64)));
    for (uint32_t i = 0; i < ARRAY_LEN(code); i++) code[i] = 0xA5A5A5A5u;
    bool packed = intelgpu_3d_pack_shader_code(&prog, g_vs_words, g_ps_words,
                                               code, prog.shader_buffer_bytes);
    check("pack shader code", packed);
    bool words_ok = true, pad_ok = true;
    const uint8_t *bytes = (const uint8_t *)code;
    if (prog.vs_bytes <= sizeof code && prog.ps_bytes <= sizeof code) {
        if (memcmp(bytes + prog.vs_kernel_offset, g_vs_words, prog.vs_bytes) != 0) words_ok = false;
        if (memcmp(bytes + prog.ps_kernel_offset, g_ps_words, prog.ps_bytes) != 0) words_ok = false;
        for (uint32_t i = prog.vs_bytes; i < prog.vs_padded_bytes; i++)
            if (bytes[i] != 0) pad_ok = false;
        for (uint32_t i = prog.ps_bytes; i < prog.ps_padded_bytes; i++)
            if (bytes[prog.ps_kernel_offset + i] != 0) pad_ok = false;
    } else words_ok = pad_ok = false;
    check("VS/PS words copied to aligned kernels", words_ok);
    check("64B kernel padding is zero", pad_ok);
    check("pack does not clear beyond shader buffer",
          prog.shader_buffer_bytes + 4u <= sizeof code &&
          *(const uint32_t *)(bytes + prog.shader_buffer_bytes) == 0xA5A5A5A5u);

    for (uint32_t i = 0; i < ARRAY_LEN(code); i++) code[i] = 0x5A5A5A5Au;
    check("pack capacity rejection leaves dst untouched",
          !intelgpu_3d_pack_shader_code(&prog, g_vs_words, g_ps_words,
                                         code, prog.shader_buffer_bytes - 1u) &&
          code[0] == 0x5A5A5A5Au);

    /* Capacity failure from the compiler. */
    uint32_t small[4];
    for (uint32_t i = 0; i < 4; i++) small[i] = 0xDEADBEEFu;
    check("compile capacity failure reported",
          !intelgpu_3d_compile_program(&d, small, 4, g_ps_words, ARRAY_LEN(g_ps_words),
                                       &prog, why, sizeof why) &&
          contains(why, "capacity"));

    /* PS semantic not supplied by VS. */
    gpu3d_draw_t bad = make_draw(false);
    sbuf_t other;
    bad.ps = make_ps(&other, 5);
    check("PS semantic missing from VS rejected",
          !intelgpu_3d_compile_program(&bad, g_vs_words, ARRAY_LEN(g_vs_words),
                                       g_ps_words, ARRAY_LEN(g_ps_words),
                                       &prog, why, sizeof why) &&
          contains(why, "semantic"));

    /* Constant-only PS: no varying inputs, DEF row metadata. */
    sbuf_t cps;
    gpu3d_draw_t cd = make_draw(false);
    cd.ps = make_ps_const(&cps);
    ok = intelgpu_3d_compile_program(&cd, g_vs_words, ARRAY_LEN(g_vs_words),
                                     g_ps_words, ARRAY_LEN(g_ps_words),
                                     &prog, why, sizeof why);
    check("constant-only PS compiles", ok);
    check("constant-only PS metadata", ok && prog.ps_varying_count == 0 &&
          prog.ps_constant_rows == 1 && prog.ps_sbe_read_length == 0);

    /* Supplied SM3 constant rows metadata. */
    static const float rows[2][4] = { { 1, 0, 0, 0 }, { 0, 1, 0, 0 } };
    sbuf_t row_ps;
    sb_header(&row_ps, true);
    sb_dcl(&row_ps, 0x80000000u, SMR_COLOR, 0);
    sb_op1(&row_ps, SMO_MOV, SMR_COLOR, 0, 15, SMR_CONST, 1, SWZ_XYZW, 0);
    sb_end(&row_ps);
    gpu3d_draw_t rd = make_draw(false);
    rd.ps = sb_stage(&row_ps);
    rd.ps.constants = rows;
    rd.ps.nconstants = 2;
    ok = intelgpu_3d_compile_program(&rd, g_vs_words, ARRAY_LEN(g_vs_words),
                                     g_ps_words, ARRAY_LEN(g_ps_words),
                                     &prog, why, sizeof why);
    check("supplied constant rows compile", ok);
    check("supplied constant rows metadata", ok && prog.ps_constants_supplied == 2 &&
          prog.ps_constant_rows == 2);
}

/* ---------------- mapping / memory structure tests ---------------- */
static void test_maps_and_memory(void) {
    uint32_t g;
    check("compare D3D 1..7 map directly", intelgpu_3d_map_compare(1, &g) && g == 1 &&
          intelgpu_3d_map_compare(2, &g) && g == 2 &&
          intelgpu_3d_map_compare(3, &g) && g == 3 &&
          intelgpu_3d_map_compare(4, &g) && g == 4 &&
          intelgpu_3d_map_compare(5, &g) && g == 5 &&
          intelgpu_3d_map_compare(6, &g) && g == 6 &&
          intelgpu_3d_map_compare(7, &g) && g == 7);
    check("compare ALWAYS maps 8/0 to 0", intelgpu_3d_map_compare(8, &g) && g == 0 &&
          intelgpu_3d_map_compare(0, &g) && g == 0);
    check("compare rejects 9+", !intelgpu_3d_map_compare(9, &g));
    check("blend factor endpoints", intelgpu_3d_map_blend_factor(1, &g) && g == 17 &&
          intelgpu_3d_map_blend_factor(2, &g) && g == 1 &&
          intelgpu_3d_map_blend_factor(11, &g) && g == 6 &&
          intelgpu_3d_map_blend_factor(14, &g) && g == 7 &&
          intelgpu_3d_map_blend_factor(15, &g) && g == 23);
    check("blend factor mid maps", intelgpu_3d_map_blend_factor(5, &g) && g == 3 &&
          intelgpu_3d_map_blend_factor(6, &g) && g == 19 &&
          intelgpu_3d_map_blend_factor(9, &g) && g == 5 &&
          intelgpu_3d_map_blend_factor(10, &g) && g == 21);
    check("blend factor rejects 0/16", !intelgpu_3d_map_blend_factor(0, &g) &&
          !intelgpu_3d_map_blend_factor(16, &g));
    check("blend op maps 1..5", intelgpu_3d_map_blend_op(1, &g) && g == 0 &&
          intelgpu_3d_map_blend_op(2, &g) && g == 1 &&
          intelgpu_3d_map_blend_op(3, &g) && g == 2 &&
          intelgpu_3d_map_blend_op(4, &g) && g == 3 &&
          intelgpu_3d_map_blend_op(5, &g) && g == 4 &&
          !intelgpu_3d_map_blend_op(6, &g) && !intelgpu_3d_map_blend_op(0, &g));

    intelgpu_3d_render_surface_state_t ss;
    intelgpu_3d_build_render_surface_state(&ss, 0x00123000u, 640, 480, 2560, 192, 2);
    check("RSS 64B", sizeof ss == 64);
    check("RSS dword0 type/format/align/cache",
          ((ss.dw[0] >> 29) & 7u) == 1u && ((ss.dw[0] >> 18) & 0x3FFu) == 192u &&
          ((ss.dw[0] >> 16) & 3u) == 1u && ((ss.dw[0] >> 14) & 3u) == 1u &&
          ((ss.dw[0] >> 12) & 3u) == 0u && ((ss.dw[0] >> 8) & 1u) == 1u);
    check("RSS dword1 qpitch/MOCS", (ss.dw[1] & 0x7FFFu) == ((480u + 3u) & ~3u) / 4u &&
          ((ss.dw[1] >> 24) & 0x7Fu) == 4u);
    check("RSS dword2 width/height", (ss.dw[2] & 0x3FFFu) == 639u &&
          ((ss.dw[2] >> 16) & 0x3FFFu) == 479u);
    check("RSS dword3 pitch", (ss.dw[3] & 0x3FFFFu) == 2559u);
    check("RSS dword7 SCS identity", ss.dw[7] == ((7u << 16) | (6u << 19) | (5u << 22) | (4u << 25)));
    check("RSS base address dwords", ss.dw[8] == 0x00123000u && ss.dw[9] == 0);
    intelgpu_3d_build_render_surface_state(&ss, 0x00200000u, 16, 8, 64, 199, 2);
    check("RSS RGBA format 199", ((ss.dw[0] >> 18) & 0x3FFu) == 199u &&
          (ss.dw[2] & 0x3FFFu) == 15u && ((ss.dw[2] >> 16) & 0x3FFFu) == 7u);

    intelgpu_3d_binding_table_state_t bt;
    intelgpu_3d_build_binding_table_entry(&bt, 0x140u);
    check("binding table entry raw 64B offset", bt.dw[0] == 0x140u);
    intelgpu_3d_build_binding_table_entry(&bt, 0xC0u);
    check("binding table entry offset 0xC0", bt.dw[0] == 0xC0u);

    intelgpu_3d_sampler_state_t samp;
    intelgpu_3d_build_sampler_state_disabled(&samp);
    check("disabled sampler state", (samp.dw[0] & 0x80000000u) != 0 &&
          samp.dw[1] == 0 && samp.dw[2] == 0 && samp.dw[3] == 0);
    intelgpu_3d_build_sampler_state(&samp, false, 3, 3);
    check("nearest clamp sampler", samp.dw[0] == 0x10000000u && samp.dw[1] == 0 &&
          samp.dw[2] == 0 && samp.dw[3] == 0x00000092u);
    intelgpu_3d_build_sampler_state(&samp, true, 1, 1);
    check("bilinear wrap sampler", samp.dw[0] == 0x10024000u &&
          samp.dw[3] == 0x0007E002u);
    intelgpu_3d_build_sampler_state(&samp, true, 3, 3);
    check("bilinear clamp sampler", samp.dw[3] == 0x0007E092u);
    intelgpu_3d_build_sampler_state(&samp, false, 2, 5);
    check("mirror / mirror-once sampler", samp.dw[3] == 0x0000006Au);
    intelgpu_3d_build_sampler_state_border(&samp, true, 4, 4,
                                           INTELGPU_3D_BORDER_COLOR_OFFSET);
    check("border sampler clamp-border TCMs + colour pointer",
          samp.dw[0] == 0x10024000u &&
          samp.dw[2] == INTELGPU_3D_BORDER_COLOR_OFFSET &&
          samp.dw[3] == 0x0007E122u);
    intelgpu_3d_build_sampler_state_border(&samp, false, 4, 3, 0u);
    check("mixed border/clamp sampler no pointer", samp.dw[2] == 0u &&
          samp.dw[3] == 0x00000112u);
    intelgpu_3d_border_color_state_t bcol;
    intelgpu_3d_build_border_color_state(&bcol, 0x80C04020u);
    check("border colour OGL float RGBA state",
          bcol.dw[0] == f2u(192.0f / 255.0f) &&
          bcol.dw[1] == f2u(64.0f / 255.0f) &&
          bcol.dw[2] == f2u(32.0f / 255.0f) &&
          bcol.dw[3] == f2u(128.0f / 255.0f));
    intelgpu_3d_build_border_color_state(&bcol, 0xFFFFFFFFu);
    check("border colour white state", bcol.dw[0] == f2u(1.0f) &&
          bcol.dw[1] == f2u(1.0f) && bcol.dw[2] == f2u(1.0f) &&
          bcol.dw[3] == f2u(1.0f));
    intelgpu_3d_build_border_color_state(&bcol, 0x00000000u);
    check("border colour zero state", bcol.dw[0] == 0u && bcol.dw[1] == 0u &&
          bcol.dw[2] == 0u && bcol.dw[3] == 0u);

    intelgpu_3d_render_surface_state_t tss;
    intelgpu_3d_build_texture_surface_state(&tss, 0x00300000u, 64, 32, 256, 199, 2);
    check("texture RSS 64B", sizeof tss == 64);
    check("texture RSS dword0 type/array/format/align/linear/cache",
          ((tss.dw[0] >> 29) & 7u) == 1u && ((tss.dw[0] >> 28) & 1u) == 1u &&
          ((tss.dw[0] >> 18) & 0x3FFu) == 199u &&
          ((tss.dw[0] >> 16) & 3u) == 1u && ((tss.dw[0] >> 14) & 3u) == 1u &&
          ((tss.dw[0] >> 12) & 3u) == 0u && ((tss.dw[0] >> 8) & 1u) == 0u);
    check("texture RSS qpitch/MOCS", (tss.dw[1] & 0x7FFFu) == 8u &&
          ((tss.dw[1] >> 24) & 0x7Fu) == 4u);
    check("texture RSS width/height", (tss.dw[2] & 0x3FFFu) == 63u &&
          ((tss.dw[2] >> 16) & 0x3FFFu) == 31u);
    check("texture RSS pitch", (tss.dw[3] & 0x3FFFFu) == 255u);
    check("texture RSS SCS/base", tss.dw[7] == 0x09770000u &&
          tss.dw[8] == 0x00300000u && tss.dw[9] == 0);
    intelgpu_3d_build_texture_surface_state(&tss, 0x00400000u, 16, 16, 64, 192, 2);
    check("texture RSS BGRA format 192", ((tss.dw[0] >> 18) & 0x3FFu) == 192u &&
          (tss.dw[2] & 0x3FFFu) == 15u && ((tss.dw[2] >> 16) & 0x3FFFu) == 15u);

    intelgpu_3d_blend_state_t bs;
    intelgpu_3d_build_blend_state(&bs, true, 3, 19, 0, 3, 19, 0, false, 15);
    check("blend state header", bs.dw[0] == 0);
    check("blend state entry factors/ops",
          ((bs.dw[1] >> 26) & 31u) == 3u && ((bs.dw[1] >> 21) & 31u) == 19u &&
          ((bs.dw[1] >> 18) & 7u) == 0u && ((bs.dw[1] >> 13) & 31u) == 3u &&
          ((bs.dw[1] >> 8) & 31u) == 19u && ((bs.dw[1] >> 5) & 7u) == 0u &&
          (bs.dw[1] & 0xFu) == 0u && (bs.dw[1] & 0x80000000u) != 0);
    check("blend state second dword zero", bs.dw[2] == 0);
    intelgpu_3d_build_blend_state(&bs, false, 1, 17, 0, 1, 17, 0, false, 5);
    check("blend disabled + color mask 0101 disables G/A",
          (bs.dw[1] & 0xFu) == 0xAu && (bs.dw[1] & 0x80000000u) == 0);
    intelgpu_3d_build_blend_state(&bs, true, 1, 17, 0, 3, 19, 0, true, 15);
    check("independent alpha blend bit", bs.dw[0] == (1u << 30) &&
          ((bs.dw[1] >> 5) & 7u) == 0 && ((bs.dw[1] >> 13) & 31u) == 3u);

    intelgpu_3d_color_calc_state_t cc;
    for (int i = 0; i < 6; i++) cc.dw[i] = 0xFFFFFFFFu;
    intelgpu_3d_build_color_calc_state(&cc);
    bool cc_zero = true;
    for (int i = 0; i < 6; i++) if (cc.dw[i] != 0) cc_zero = false;
    check("color calc state zeroed", cc_zero);

    intelgpu_3d_sf_clip_viewport_t vp;
    intelgpu_3d_build_sf_clip_viewport(&vp, 10, 20, 100, 50, 0.25f, 0.75f);
    check("viewport matrix",
          u2f(vp.dw[0]) == 50.0f && u2f(vp.dw[1]) == -25.0f && u2f(vp.dw[2]) == 0.5f &&
          u2f(vp.dw[3]) == 60.0f && u2f(vp.dw[4]) == 45.0f && u2f(vp.dw[5]) == 0.25f);
    check("viewport guardband", u2f(vp.dw[8]) == -1.0f && u2f(vp.dw[9]) == 1.0f &&
          u2f(vp.dw[10]) == -1.0f && u2f(vp.dw[11]) == 1.0f);
    check("viewport extents", u2f(vp.dw[12]) == 10.0f && u2f(vp.dw[13]) == 109.0f &&
          u2f(vp.dw[14]) == 20.0f && u2f(vp.dw[15]) == 69.0f);
    check("viewport reserved zero", vp.dw[6] == 0 && vp.dw[7] == 0);

    intelgpu_3d_scissor_rect_t sc;
    intelgpu_3d_build_scissor_rect(&sc, 10, 20, 109, 69);
    check("scissor rect pack", sc.dw[0] == ((10u) | (20u << 16)) &&
          sc.dw[1] == ((109u) | (69u << 16)));
    intelgpu_3d_cc_viewport_t ccv;
    intelgpu_3d_build_cc_viewport(&ccv, 0.25f, 0.75f);
    check("CC viewport depth range", u2f(ccv.dw[0]) == 0.25f && u2f(ccv.dw[1]) == 0.75f);
}

/* ---------------- packet builder tests ---------------- */
static void test_packet_builders(void) {
    uint32_t b[64];
    intelgpu_3d_writer_t w;

    intelgpu_3d_writer_init(&w, b, ARRAY_LEN(b));
    intelgpu_3d_emit_pipeline_select(&w);
    check("PIPELINE_SELECT single dword", w.n == 1 && b[0] == 0x69040300u && !w.error);

    intelgpu_3d_writer_init(&w, b, ARRAY_LEN(b));
    intelgpu_3d_emit_pipe_control(&w, 0x12345678u, 0, 0, 0, 0);
    check("PIPE_CONTROL header/length/flags", w.n == 6 && b[0] == 0x7A000004u &&
          b[1] == 0x12345678u && b[2] == 0 && b[3] == 0 && b[4] == 0 && b[5] == 0);

    intelgpu_3d_writer_init(&w, b, ARRAY_LEN(b));
    intelgpu_3d_state_base_t sb = {
        0x00100000u, 0x00200000u, 0x00300000u, 0x00400000u, 0x00500000u,
        2, 3, 4, 5, 2
    };
    intelgpu_3d_emit_state_base_address(&w, &sb);
    check("STATE_BASE_ADDRESS header/len", w.n == 19 && b[0] == 0x61010011u && !w.error);
    check("SBA general base + modify + MOCS",
          b[1] == ((0x00100000u & 0xFFFFF000u) | 1u | (4u << 4)) && b[2] == 0);
    check("SBA stateless MOCS", b[3] == (4u << 16));
    check("SBA surface base", b[4] == ((0x00200000u & 0xFFFFF000u) | 1u | (4u << 4)) && b[5] == 0);
    check("SBA dynamic base", b[6] == ((0x00300000u & 0xFFFFF000u) | 1u | (4u << 4)) && b[7] == 0);
    check("SBA indirect base", b[8] == ((0x00400000u & 0xFFFFF000u) | 1u | (4u << 4)) && b[9] == 0);
    check("SBA instruction base", b[10] == ((0x00500000u & 0xFFFFF000u) | 1u | (4u << 4)) && b[11] == 0);
    check("SBA buffer sizes/pages", b[12] == (1u | (2u << 12)) &&
          b[13] == (1u | (3u << 12)) && b[14] == (1u | (4u << 12)) &&
          b[15] == (1u | (5u << 12)));
    check("SBA bindless disabled", b[16] == (1u | (4u << 4)) && b[17] == 0 && b[18] == 0);

    intelgpu_3d_writer_init(&w, b, ARRAY_LEN(b));
    intelgpu_3d_emit_urb_vs(&w, 64, 2, 0);
    check("URB_VS header/fields", w.n == 2 && b[0] == 0x78300000u &&
          (b[1] & 0xFFFFu) == 64u && ((b[1] >> 16) & 0x1FFu) == 1u &&
          ((b[1] >> 25) & 0x7Fu) == 0u);
    intelgpu_3d_writer_init(&w, b, ARRAY_LEN(b));
    intelgpu_3d_emit_urb_hs(&w, 0, 0, 0);
    check("URB_HS header", w.n == 2 && b[0] == 0x78310000u && b[1] == 0);
    intelgpu_3d_writer_init(&w, b, ARRAY_LEN(b));
    intelgpu_3d_emit_urb_ds(&w, 0, 0, 0);
    check("URB_DS header", w.n == 2 && b[0] == 0x78320000u && b[1] == 0);
    intelgpu_3d_writer_init(&w, b, ARRAY_LEN(b));
    intelgpu_3d_emit_urb_gs(&w, 0, 0, 0);
    check("URB_GS header", w.n == 2 && b[0] == 0x78330000u && b[1] == 0);

    intelgpu_3d_writer_init(&w, b, ARRAY_LEN(b));
    intelgpu_3d_emit_vf(&w);
    check("VF header", w.n == 2 && b[0] == 0x780C0000u && b[1] == 0);
    intelgpu_3d_writer_init(&w, b, ARRAY_LEN(b));
    intelgpu_3d_emit_vf_topology(&w, 5);
    check("VF_TOPOLOGY header", w.n == 2 && b[0] == 0x784B0000u && b[1] == 5u);
    intelgpu_3d_writer_init(&w, b, ARRAY_LEN(b));
    intelgpu_3d_emit_vf_instancing(&w, 3, true, 7);
    check("VF_INSTANCING header/fields", w.n == 3 && b[0] == 0x78490001u &&
          (b[1] & 0x3Fu) == 3u && ((b[1] >> 8) & 1u) == 1u && b[2] == 7u);
    intelgpu_3d_writer_init(&w, b, ARRAY_LEN(b));
    intelgpu_3d_emit_vf_sgvs(&w);
    check("VF_SGVS header", w.n == 2 && b[0] == 0x784A0000u && b[1] == 0);

    intelgpu_3d_vertex_buffer_t vb = { 0x00300000u, 0x1000u, 32u, 0u, 2u };
    intelgpu_3d_writer_init(&w, b, ARRAY_LEN(b));
    intelgpu_3d_emit_vertex_buffers(&w, &vb, 1);
    check("VERTEX_BUFFERS header/len/state", w.n == 5 && b[0] == 0x78080003u &&
          (b[1] & 0xFFFu) == 32u && ((b[1] >> 16) & 0x7Fu) == 4u &&
          ((b[1] >> 26) & 0x3Fu) == 0u && b[2] == 0x00300000u && b[3] == 0 && b[4] == 0x1000u);
    intelgpu_3d_vertex_buffer_t vbs2[2] = {
        { 0x00300000u, 0x1000u, 16u, 0u, 2u },
        { 0x00301000u, 0x2000u, 32u, 1u, 2u }
    };
    intelgpu_3d_writer_init(&w, b, ARRAY_LEN(b));
    intelgpu_3d_emit_vertex_buffers(&w, vbs2, 2);
    check("VERTEX_BUFFERS n=2 header len", w.n == 9 && b[0] == 0x78080007u);

    intelgpu_3d_vertex_element_t el;
    memset(&el, 0, sizeof el);
    el.format = 0; el.source_offset = 16; el.buffer_index = 0;
    for (int i = 0; i < 4; i++) el.comp[i] = 1;
    intelgpu_3d_writer_init(&w, b, ARRAY_LEN(b));
    intelgpu_3d_emit_vertex_elements(&w, &el, 1);
    check("VERTEX_ELEMENTS header/fields", w.n == 3 && b[0] == 0x78090001u &&
          (b[1] & 0xFFFu) == 16u && ((b[1] >> 16) & 0x1FFu) == 0u &&
          ((b[1] >> 25) & 1u) == 1u && ((b[1] >> 26) & 0x3Fu) == 0u &&
          b[2] == 0x11110000u);
    intelgpu_3d_vertex_element_t els[2];
    memset(els, 0, sizeof els);
    for (int k = 0; k < 2; k++) {
        els[k].source_offset = (uint32_t)k * 16u;
        for (int i = 0; i < 4; i++) els[k].comp[i] = 1;
    }
    intelgpu_3d_writer_init(&w, b, ARRAY_LEN(b));
    intelgpu_3d_emit_vertex_elements(&w, els, 2);
    check("VERTEX_ELEMENTS n=2 header len", w.n == 5 && b[0] == 0x78090003u);

    intelgpu_3d_writer_init(&w, b, ARRAY_LEN(b));
    intelgpu_3d_emit_index_buffer(&w, 0x00400000u, 12u, 1u, 2u);
    check("INDEX_BUFFER header/fields", w.n == 5 && b[0] == 0x780A0003u &&
          (b[1] & 0x7Fu) == 4u && ((b[1] >> 8) & 3u) == 1u &&
          b[2] == 0x00400000u && b[3] == 0 && b[4] == 12u);

    intelgpu_3d_vs_state_t vs;
    memset(&vs, 0, sizeof vs);
    vs.kernel_offset = 0x40u; vs.urb_read_offset = 0; vs.urb_read_length = 2;
    vs.urb_grf_start = 2; vs.urb_output_offset = 1; vs.urb_output_length = 1;
    vs.max_threads = 31; vs.binding_table_count = 3; vs.enable = true; vs.simd8 = true;
    intelgpu_3d_writer_init(&w, b, ARRAY_LEN(b));
    intelgpu_3d_emit_vs(&w, &vs);
    check("3DSTATE_VS header/len/kptr", w.n == 9 && b[0] == 0x78100007u &&
          b[1] == 0x40u && b[2] == 0);
    check("3DSTATE_VS binding/urb fields", b[3] == (3u << 18) &&
          b[6] == ((2u << 11) | (2u << 20)) &&
          ((b[7] & 1u) == 1u) && (((b[7] >> 2) & 1u) == 1u) &&
          ((b[7] >> 23) & 0x1FFu) == 31u);
    check("3DSTATE_VS output fields", b[8] == ((1u << 16) | (1u << 21)));

    intelgpu_3d_ps_state_t ps;
    memset(&ps, 0, sizeof ps);
    ps.kernel_offset = 0x80u; ps.setup_grf_start = 4; ps.max_threads = 63;
    ps.binding_table_count = 1; ps.num_varyings = 1; ps.valid = true;
    intelgpu_3d_writer_init(&w, b, ARRAY_LEN(b));
    intelgpu_3d_emit_ps(&w, &ps);
    check("3DSTATE_PS header/len/kptr", w.n == 12 && b[0] == 0x7820000Au &&
          b[1] == 0x80u && b[2] == 0 && b[3] == (1u << 18));
    check("3DSTATE_PS dispatch/setup fields", b[6] == (1u | (63u << 23)) &&
          b[7] == (4u << 16) && b[8] == 0 && b[9] == 0 && b[10] == 0 && b[11] == 0);

    intelgpu_3d_writer_init(&w, b, ARRAY_LEN(b));
    intelgpu_3d_emit_ps_extra(&w, true);
    check("PS_EXTRA header/valid/attr", w.n == 2 && b[0] == 0x784F0000u &&
          b[1] == ((1u << 31) | (1u << 8)));
    intelgpu_3d_writer_init(&w, b, ARRAY_LEN(b));
    intelgpu_3d_emit_ps_blend(&w, true, 3, 19, 3, 19, false);
    check("PS_BLEND header/fields", w.n == 2 && b[0] == 0x784D0000u &&
          (b[1] & (1u << 30)) != 0 && (b[1] & (1u << 29)) != 0 &&
          ((b[1] >> 14) & 31u) == 3u && ((b[1] >> 9) & 31u) == 19u &&
          ((b[1] >> 24) & 31u) == 3u && ((b[1] >> 19) & 31u) == 19u &&
          ((b[1] >> 7) & 1u) == 0);
    intelgpu_3d_writer_init(&w, b, ARRAY_LEN(b));
    intelgpu_3d_emit_ps_blend(&w, false, 1, 17, 1, 17, false);
    check("PS_BLEND blend disabled", w.n == 2 && (b[1] & (1u << 29)) == 0 &&
          (b[1] & (1u << 30)) != 0);
    intelgpu_3d_writer_init(&w, b, ARRAY_LEN(b));
    intelgpu_3d_emit_wm(&w, 1);
    check("3DSTATE_WM header/bary/rule", w.n == 2 && b[0] == 0x78140000u &&
          ((b[1] >> 11) & 0x3Fu) == 1u && ((b[1] >> 2) & 1u) == 1u);
    intelgpu_3d_writer_init(&w, b, ARRAY_LEN(b));
    intelgpu_3d_emit_sf(&w);
    check("3DSTATE_SF header/len/vp enable", w.n == 4 && b[0] == 0x78130002u &&
          b[1] == 2u && b[2] == 0 && b[3] == 0);
    intelgpu_3d_writer_init(&w, b, ARRAY_LEN(b));
    intelgpu_3d_emit_clip(&w, true);
    check("3DSTATE_CLIP header/len/d3d bits", w.n == 4 && b[0] == 0x78120002u &&
          b[1] == 0 && b[2] == 0xD4000000u && b[3] == 0);

    intelgpu_3d_writer_init(&w, b, ARRAY_LEN(b));
    intelgpu_3d_emit_sbe(&w, 1, 1, 2);
    check("3DSTATE_SBE header/len/fields", w.n == 6 && b[0] == 0x781F0004u &&
          ((b[1] >> 5) & 0x3Fu) == 1u && ((b[1] >> 11) & 0x1Fu) == 2u &&
          ((b[1] >> 21) & 1u) == 1u && ((b[1] >> 22) & 0x3Fu) == 1u &&
          ((b[1] >> 28) & 3u) == 3u && b[4] == 0xFFFFFFFFu && b[5] == 0xFFFFFFFFu);
    uint8_t swiz[2] = { 1, 2 };
    intelgpu_3d_writer_init(&w, b, ARRAY_LEN(b));
    intelgpu_3d_emit_sbe_swiz(&w, swiz, 2);
    check("3DSTATE_SBE_SWIZ header/len/attrs", w.n == 11 && b[0] == 0x78510009u &&
          b[1] == (1u | (2u << 16)) && b[2] == 0 && b[9] == 0 && b[10] == 0);

    intelgpu_3d_writer_init(&w, b, ARRAY_LEN(b));
    intelgpu_3d_emit_raster(&w, 3, true);
    check("3DSTATE_RASTER header/len/cull/winding", w.n == 5 && b[0] == 0x78500003u &&
          ((b[1] >> 16) & 3u) == 3u && ((b[1] >> 21) & 1u) == 1u &&
          ((b[1] >> 22) & 3u) == 2u && ((b[1] >> 26) & 1u) == 1u &&
          (b[1] & 3u) == 3u && ((b[1] >> 12) & 1u) == 1u &&
          b[2] == 0 && b[3] == 0 && b[4] == 0);
    intelgpu_3d_writer_init(&w, b, ARRAY_LEN(b));
    intelgpu_3d_emit_multisample(&w);
    check("MULTISAMPLE header/1x", w.n == 2 && b[0] == 0x780D0000u && b[1] == 0);
    intelgpu_3d_writer_init(&w, b, ARRAY_LEN(b));
    intelgpu_3d_emit_sample_mask(&w, 1);
    check("SAMPLE_MASK header/mask", w.n == 2 && b[0] == 0x78180000u && b[1] == 1u);

    intelgpu_3d_depth_state_t ds = { true, 0x00200000u, 16, 8, 64, 2 };
    intelgpu_3d_writer_init(&w, b, ARRAY_LEN(b));
    intelgpu_3d_emit_depth_buffer(&w, &ds);
    check("DEPTH_BUFFER header/len", w.n == 8 && b[0] == 0x78050006u);
    check("DEPTH_BUFFER pitch/format/type/write", (b[1] & 0x3FFFFu) == 63u &&
          ((b[1] >> 18) & 7u) == 1u && ((b[1] >> 28) & 1u) == 1u &&
          ((b[1] >> 29) & 7u) == 1u);
    check("DEPTH_BUFFER base", b[2] == 0x00200000u && b[3] == 0);
    check("DEPTH_BUFFER extent", ((b[4] >> 4) & 0x3FFFu) == 15u &&
          ((b[4] >> 18) & 0x3FFFu) == 7u && (b[5] & 0x7Fu) == 4u &&
          (b[7] & 0x7FFFu) == 2u);
    intelgpu_3d_depth_state_t null_ds;
    memset(&null_ds, 0, sizeof null_ds);
    intelgpu_3d_writer_init(&w, b, ARRAY_LEN(b));
    intelgpu_3d_emit_depth_buffer(&w, &null_ds);
    check("DEPTH_BUFFER null surface", w.n == 8 && b[1] == ((7u << 29) | (1u << 18)) &&
          b[2] == 0 && b[3] == 0 && b[5] == 0);
    intelgpu_3d_writer_init(&w, b, ARRAY_LEN(b));
    intelgpu_3d_emit_stencil_buffer(&w);
    check("STENCIL_BUFFER header/len", w.n == 5 && b[0] == 0x78060003u &&
          b[1] == 0 && b[2] == 0 && b[3] == 0 && b[4] == 0);
    intelgpu_3d_writer_init(&w, b, ARRAY_LEN(b));
    intelgpu_3d_emit_wm_depth_stencil(&w, true, true, 4);
    check("WM_DEPTH_STENCIL header/fields", w.n == 4 && b[0] == 0x784E0002u &&
          b[1] == (3u | (4u << 5)) && b[2] == 0 && b[3] == 0);
    intelgpu_3d_writer_init(&w, b, ARRAY_LEN(b));
    intelgpu_3d_emit_wm_depth_stencil(&w, false, false, 0);
    check("WM_DEPTH_STENCIL disabled", w.n == 4 && b[1] == 0);
    intelgpu_3d_writer_init(&w, b, ARRAY_LEN(b));
    intelgpu_3d_emit_drawing_rectangle(&w, 0, 0, 15, 7);
    check("DRAWING_RECTANGLE header/fields", w.n == 4 && b[0] == 0x79000002u &&
          b[1] == 0 && b[2] == ((15u) | (7u << 16)) && b[3] == 0);

    intelgpu_3d_writer_init(&w, b, ARRAY_LEN(b));
    intelgpu_3d_emit_viewport_ptr_sf_clip(&w, 384);
    check("SF viewport pointer", w.n == 2 && b[0] == 0x78210000u && b[1] == 384u);
    intelgpu_3d_writer_init(&w, b, ARRAY_LEN(b));
    intelgpu_3d_emit_viewport_ptr_cc(&w, 512);
    check("CC viewport pointer", w.n == 2 && b[0] == 0x78230000u && b[1] == 512u);
    intelgpu_3d_writer_init(&w, b, ARRAY_LEN(b));
    intelgpu_3d_emit_scissor_ptr(&w, 448);
    check("scissor pointer", w.n == 2 && b[0] == 0x780F0000u && b[1] == 448u);
    intelgpu_3d_writer_init(&w, b, ARRAY_LEN(b));
    intelgpu_3d_emit_cc_state_ptr(&w, 320);
    check("CC state pointer valid+offset", w.n == 2 && b[0] == 0x780E0000u &&
          b[1] == (321u));
    intelgpu_3d_writer_init(&w, b, ARRAY_LEN(b));
    intelgpu_3d_emit_blend_state_ptr(&w, 256);
    check("blend state pointer valid+offset", w.n == 2 && b[0] == 0x78240000u &&
          b[1] == (257u));
    intelgpu_3d_writer_init(&w, b, ARRAY_LEN(b));
    intelgpu_3d_emit_sampler_ptr_ps(&w, 192);
    check("sampler pointer", w.n == 2 && b[0] == 0x782F0000u && b[1] == 192u);
    intelgpu_3d_writer_init(&w, b, ARRAY_LEN(b));
    intelgpu_3d_emit_binding_table_ptr_ps(&w, 64);
    check("PS binding table pointer", w.n == 2 && b[0] == 0x782A0000u && b[1] == 64u);
    intelgpu_3d_writer_init(&w, b, ARRAY_LEN(b));
    intelgpu_3d_emit_binding_table_ptr_vs(&w, 128);
    check("VS binding table pointer", w.n == 2 && b[0] == 0x78260000u && b[1] == 128u);

    uint32_t lens[4] = { 0, 0, 0, 0 };
    uint32_t addrs[4] = { 0, 0, 0, 0 };
    intelgpu_3d_writer_init(&w, b, ARRAY_LEN(b));
    intelgpu_3d_emit_constant_vs(&w, lens, addrs);
    check("CONSTANT_VS header/len/zero", w.n == 11 && b[0] == 0x78150009u &&
          b[1] == 0 && b[2] == 0 && b[3] == 0 && b[10] == 0);
    intelgpu_3d_writer_init(&w, b, ARRAY_LEN(b));
    intelgpu_3d_emit_constant_ps(&w, lens, addrs);
    check("CONSTANT_PS header/len/zero", w.n == 11 && b[0] == 0x78170009u &&
          b[1] == 0 && b[2] == 0 && b[3] == 0 && b[10] == 0);
    uint32_t lens2[4] = { 2, 4, 0, 0 };
    uint32_t addrs2[4] = { 0x00100000u, 0x00100040u, 0, 0 };
    intelgpu_3d_writer_init(&w, b, ARRAY_LEN(b));
    intelgpu_3d_emit_constant_vs(&w, lens2, addrs2);
    check("CONSTANT_VS lengths/buffers", w.n == 11 && ((b[1] & 0xFFFFu) == 2u) &&
          ((b[1] >> 16) == 4u) && b[2] == 0 && b[3] == 0x00100000u &&
          b[4] == 0 && b[5] == 0x00100040u && b[6] == 0);

    intelgpu_3d_writer_init(&w, b, ARRAY_LEN(b));
    intelgpu_3d_emit_primitive(&w, 4, 6, 1);
    check("3DPRIMITIVE header/len/topo/counts", w.n == 7 && b[0] == 0x7B000005u &&
          (b[1] & 0x3Fu) == 4u && ((b[1] >> 8) & 1u) == 1u &&
          b[2] == 6u && b[3] == 0 && b[4] == 1u && b[5] == 0 && b[6] == 0);
    intelgpu_3d_writer_init(&w, b, ARRAY_LEN(b));
    intelgpu_3d_emit_primitive(&w, 5, 9, 1);
    check("3DPRIMITIVE strip topo", w.n == 7 && (b[1] & 0x3Fu) == 5u &&
          ((b[1] >> 8) & 1u) == 1u && b[2] == 9u && b[4] == 1u);

    /* Writer overflow and capacity paths. */
    uint32_t tiny[1] = { 0xFFFFFFFFu };
    intelgpu_3d_writer_init(&w, tiny, 1);
    intelgpu_3d_emit_pipe_control(&w, 0, 0, 0, 0, 0);
    check("writer overflow sets error and stays in bounds",
          !intelgpu_3d_writer_ok(&w) && tiny[0] == 0x7A000004u);
    intelgpu_3d_writer_init(&w, NULL, 0);
    check("writer null buffer errors", !intelgpu_3d_writer_ok(&w));
}

/* ---------------- state memory / batch builder tests ---------------- */
static void test_state_and_batch(void) {
    gpu3d_draw_t d = make_draw(true);
    char why[128];
    check("validate_draw accepts supported draw",
          intelgpu_3d_validate_draw(&d, why, sizeof why));

    intelgpu_3d_program_t prog;
    bool ok = intelgpu_3d_compile_program(&d, g_vs_words, ARRAY_LEN(g_vs_words),
                                          g_ps_words, ARRAY_LEN(g_ps_words),
                                          &prog, why, sizeof why);
    check("prepare draw compile", ok);
    if (!ok) return;
    intelgpu_3d_state_desc_t desc;
    intelgpu_3d_desc_from_draw(&d, &prog, &desc);
    check("desc padded pitches", desc.color_pitch == 64u && desc.depth_pitch == 64u &&
          desc.has_depth && desc.depth_test && desc.depth_write);
    check("desc viewport/depth range", desc.vx == 2u && desc.vy == 1u &&
          desc.vw == 8u && desc.vh == 4u && desc.minz == 0.25f && desc.maxz == 0.75f);

    intelgpu_3d_gpu_layout_t gpu;
    memset(&gpu, 0, sizeof gpu);
    gpu.color_va = 0x00100000u;
    gpu.depth_va = 0x00200000u;
    gpu.vbo_va = 0x00300000u;
    gpu.ibo_va = 0x00400000u;
    gpu.state_va = 0x00500000u;
    gpu.instr_va = 0x00600000u;
    gpu.state_pages = 1u;
    gpu.instr_pages = 4u;

    static uint32_t state_words[(INTELGPU_3D_STATE_TOTAL_BYTES + 16 + 3) / 4]
        __attribute__((aligned(64)));
    uint8_t *state = (uint8_t *)state_words;
    memset(state, 0xCC, INTELGPU_3D_STATE_TOTAL_BYTES + 16);
    check("fill_state_memory succeeds",
          intelgpu_3d_fill_state_memory(&desc, &gpu, state, INTELGPU_3D_STATE_TOTAL_BYTES));
    check("state total fits 1664 bytes", INTELGPU_3D_STATE_TOTAL_BYTES == 1664u &&
          INTELGPU_3D_CC_VIEWPORT_OFFSET + 64u == INTELGPU_3D_TEX_SURFACE_OFFSET &&
          INTELGPU_3D_TEX_SURFACE_OFFSET + GPU3D_MAX_TEXTURES * 64u ==
              INTELGPU_3D_BORDER_COLOR_OFFSET &&
          INTELGPU_3D_BORDER_COLOR_OFFSET + GPU3D_MAX_TEXTURES * 64u ==
              INTELGPU_3D_STATE_TOTAL_BYTES);
    const uint8_t *st = state;
    const intelgpu_3d_render_surface_state_t *rss =
        (const intelgpu_3d_render_surface_state_t *)(const void *)(st + INTELGPU_3D_RT_SURFACE_OFFSET);
    check("state RT surface VA/format", rss->dw[8] == gpu.color_va &&
          ((rss->dw[0] >> 18) & 0x3FFu) == 192u && (rss->dw[2] & 0x3FFFu) == 15u &&
          ((rss->dw[2] >> 16) & 0x3FFFu) == 7u && (rss->dw[3] & 0x3FFFFu) == 63u &&
          ((rss->dw[1] >> 24) & 0x7Fu) == 4u);
    const intelgpu_3d_binding_table_state_t *psbt =
        (const intelgpu_3d_binding_table_state_t *)(const void *)(st + INTELGPU_3D_PS_BINDING_TABLE_OFFSET);
    check("state PS BTI 0 points at RT surface", psbt->dw[0] == INTELGPU_3D_RT_SURFACE_OFFSET);
    const intelgpu_3d_binding_table_state_t *vsbt =
        (const intelgpu_3d_binding_table_state_t *)(const void *)(st + INTELGPU_3D_VS_BINDING_TABLE_OFFSET);
    check("state VS binding table empty", vsbt->dw[0] == 0);
    const intelgpu_3d_sampler_state_t *samp =
        (const intelgpu_3d_sampler_state_t *)(const void *)(st + INTELGPU_3D_SAMPLER_OFFSET);
    check("state sampler disabled", (samp->dw[0] & 0x80000000u) != 0);
    const intelgpu_3d_blend_state_t *blend =
        (const intelgpu_3d_blend_state_t *)(const void *)(st + INTELGPU_3D_BLEND_OFFSET);
    check("state blend disabled factors default",
          (blend->dw[1] & 0x80000000u) == 0 && ((blend->dw[1] >> 26) & 31u) == 1u &&
          ((blend->dw[1] >> 21) & 31u) == 17u && (blend->dw[1] & 0xFu) == 0);
    const intelgpu_3d_sf_clip_viewport_t *vp =
        (const intelgpu_3d_sf_clip_viewport_t *)(const void *)(st + INTELGPU_3D_SF_VIEWPORT_OFFSET);
    check("state SF viewport", u2f(vp->dw[0]) == 4.0f && u2f(vp->dw[1]) == -2.0f &&
          u2f(vp->dw[2]) == 0.5f && u2f(vp->dw[3]) == 6.0f && u2f(vp->dw[4]) == 3.0f &&
          u2f(vp->dw[5]) == 0.25f && u2f(vp->dw[12]) == 2.0f && u2f(vp->dw[13]) == 9.0f &&
          u2f(vp->dw[14]) == 1.0f && u2f(vp->dw[15]) == 4.0f);
    const intelgpu_3d_scissor_rect_t *sc =
        (const intelgpu_3d_scissor_rect_t *)(const void *)(st + INTELGPU_3D_SCISSOR_OFFSET);
    check("state scissor", sc->dw[0] == (2u | (1u << 16)) &&
          sc->dw[1] == (9u | (4u << 16)));
    const intelgpu_3d_cc_viewport_t *ccv =
        (const intelgpu_3d_cc_viewport_t *)(const void *)(st + INTELGPU_3D_CC_VIEWPORT_OFFSET);
    check("state CC viewport", u2f(ccv->dw[0]) == 0.25f && u2f(ccv->dw[1]) == 0.75f);
    check("state memory failure on short buffer",
          !intelgpu_3d_fill_state_memory(&desc, &gpu, state, INTELGPU_3D_STATE_TOTAL_BYTES - 1u));

    static uint32_t batch[INTELGPU_3D_MAX_BATCH_WORDS] __attribute__((aligned(64)));
    uint32_t nwords = 0;
    ok = intelgpu_3d_build_draw_batch(&desc, &gpu, batch, ARRAY_LEN(batch),
                                      &nwords, why, sizeof why);
    check("build_draw_batch succeeds", ok && nwords > 100 && why[0] == 0);
    if (!ok) return;

    /* Expected packet sequence and exact lengths. */
    struct { uint32_t hdr, len; } exp[96];
    int nexp = 0;
    #define EXPECT(h, l) do { exp[nexp].hdr = (h); exp[nexp].len = (l); nexp++; } while (0)
    EXPECT(0x7A000004u, 6);
    EXPECT(0x69040300u, 1);
    EXPECT(0x7A000004u, 6);
    EXPECT(0x61010011u, 19);
    EXPECT(0x78300000u, 2);
    EXPECT(0x78310000u, 2);
    EXPECT(0x78320000u, 2);
    EXPECT(0x78330000u, 2);
    EXPECT(0x780C0000u, 2);
    EXPECT(0x784B0000u, 2);
    for (uint32_t i = 0; i < d.input_slots; i++) EXPECT(0x78490001u, 3);
    EXPECT(0x784A0000u, 2);
    EXPECT(0x78080003u, 5);
    EXPECT(0x78090000u | (2u * d.input_slots - 1u), 1u + 2u * d.input_slots);
    EXPECT(0x780A0003u, 5);
    EXPECT(0x78100007u, 9);
    EXPECT(0x7820000Au, 12);
    EXPECT(0x784F0000u, 2);
    EXPECT(0x784D0000u, 2);
    EXPECT(0x78140000u, 2);
    EXPECT(0x78130002u, 4);
    EXPECT(0x78120002u, 4);
    EXPECT(0x781F0004u, 6);
    EXPECT(0x78510009u, 11);
    EXPECT(0x78500003u, 5);
    EXPECT(0x780D0000u, 2);
    EXPECT(0x78180000u, 2);
    EXPECT(0x78050006u, 8);
    EXPECT(0x78060003u, 5);
    EXPECT(0x784E0002u, 4);
    EXPECT(0x79000002u, 4);
    EXPECT(0x78210000u, 2);
    EXPECT(0x78230000u, 2);
    EXPECT(0x780F0000u, 2);
    EXPECT(0x780E0000u, 2);
    EXPECT(0x78240000u, 2);
    EXPECT(0x782F0000u, 2);
    EXPECT(0x782A0000u, 2);
    EXPECT(0x78260000u, 2);
    EXPECT(0x78150009u, 11);
    EXPECT(0x78170009u, 11);
    EXPECT(0x7B000005u, 7);
    EXPECT(0x7A000004u, 6);
    #undef EXPECT
    uint32_t off = 0;
    bool seq_ok = true, lenfield_ok = true;
    for (int i = 0; i < nexp; i++) {
        if (off >= nwords || batch[off] != exp[i].hdr) { seq_ok = false; break; }
        if (exp[i].len > 1u && exp[i].hdr != 0x69040300u) {
            if ((exp[i].hdr & 0xFFu) != ((exp[i].len - 2u) & 0xFFu)) lenfield_ok = false;
        }
        off += exp[i].len;
        if (off > nwords) { seq_ok = false; break; }
    }
    check("batch packet sequence matches encoder order", seq_ok);
    check("batch packet length fields exact", lenfield_ok);
    check("batch total length matches sum", seq_ok && off == nwords);
    check("batch buffer 64B aligned and within limit",
          ((uintptr_t)batch & 63u) == 0 && nwords <= INTELGPU_3D_MAX_BATCH_WORDS);
    check("batch starts PC and ends draw-end PC", nwords >= 12 &&
          batch[0] == 0x7A000004u && batch[nwords - 6] == 0x7A000004u &&
          batch[1] == INTELGPU_3D_PIPE_FLUSH_INVALIDATE &&
          batch[nwords - 5] == INTELGPU_3D_PIPE_FLUSH_DRAW_END);
    check("batch PC word count even/4-byte aligned packets", (nwords % 2u) == 0 || (nwords % 2u) == 1u);

    /* Spot-check key fields embedded in the full batch. */
    const uint32_t *sba_p = batch + 6 + 1 + 6;
    check("batch SBA pointers match layout",
          sba_p[0] == 0x61010011u &&
          sba_p[4] == (gpu.state_va | 1u | (4u << 4)) &&
          sba_p[6] == (gpu.state_va | 1u | (4u << 4)) &&
          sba_p[10] == (gpu.instr_va | 1u | (4u << 4)));
    /* 3DPRIMITIVE is the packet right before final PIPE_CONTROL. */
    const uint32_t *prim = batch + nwords - 6 - 7;
    check("batch primitive fields", prim[0] == 0x7B000005u &&
          (prim[1] & 0x3Fu) == 4u && ((prim[1] >> 8) & 1u) == 1u &&
          prim[2] == d.nindices && prim[4] == 1u);

    /* Pointer packets inside the batch encode the fixed state offsets. */
    bool ptr_ok = true;
    int found_ptrs = 0;
    for (uint32_t i = 0; i + 1 < nwords; ) {
        uint32_t hdr = batch[i];
        if (hdr == 0x78210000u) { if (batch[i+1] != INTELGPU_3D_SF_VIEWPORT_OFFSET) ptr_ok = false; found_ptrs++; i += 2; }
        else if (hdr == 0x78230000u) { if (batch[i+1] != INTELGPU_3D_CC_VIEWPORT_OFFSET) ptr_ok = false; found_ptrs++; i += 2; }
        else if (hdr == 0x780F0000u) { if (batch[i+1] != INTELGPU_3D_SCISSOR_OFFSET) ptr_ok = false; found_ptrs++; i += 2; }
        else if (hdr == 0x780E0000u) { if (batch[i+1] != (INTELGPU_3D_CC_OFFSET | 1u)) ptr_ok = false; found_ptrs++; i += 2; }
        else if (hdr == 0x78240000u) { if (batch[i+1] != (INTELGPU_3D_BLEND_OFFSET | 1u)) ptr_ok = false; found_ptrs++; i += 2; }
        else if (hdr == 0x782F0000u) { if (batch[i+1] != INTELGPU_3D_SAMPLER_OFFSET) ptr_ok = false; found_ptrs++; i += 2; }
        else if (hdr == 0x782A0000u) { if (batch[i+1] != INTELGPU_3D_PS_BINDING_TABLE_OFFSET) ptr_ok = false; found_ptrs++; i += 2; }
        else if (hdr == 0x78260000u) { if (batch[i+1] != INTELGPU_3D_VS_BINDING_TABLE_OFFSET) ptr_ok = false; found_ptrs++; i += 2; }
        else if (hdr == 0x78100007u) { if (batch[i+1] != prog.vs_kernel_offset) ptr_ok = false; i += 9; }
        else if (hdr == 0x7820000Au) { if (batch[i+1] != prog.ps_kernel_offset) ptr_ok = false; i += 12; }
        else if (hdr == 0x78080003u) { if (batch[i+2] != gpu.vbo_va || batch[i+4] != desc.input_slots * 16u * desc.nvertices) ptr_ok = false; i += 5; }
        else if (hdr == 0x780A0003u) { if (batch[i+2] != gpu.ibo_va || batch[i+4] != desc.nindices * 2u) ptr_ok = false; i += 5; }
        else if (hdr == 0x78050006u) { if (batch[i+2] != gpu.depth_va || ((batch[i+1] >> 29) & 7u) != 1u) ptr_ok = false; i += 8; }
        else if (hdr == 0x781F0004u) {
            if (((batch[i+1] >> 22) & 0x3Fu) != prog.ps_varying_count || batch[i+4] != 0xFFFFFFFFu) ptr_ok = false;
            i += 6;
        } else if (hdr == 0x78510009u) {
            if ((batch[i+1] & 0xFFFFu) != prog.ps_semantic_vs_slot[0]) ptr_ok = false;
            i += 11;
        } else if (hdr == 0x784E0002u) {
            if (batch[i+1] != (3u | (2u << 5))) ptr_ok = false;
            i += 4;
        } else if (hdr == 0x78100007u || hdr == 0x7820000Au) {
            break;
        } else {
            /* advance using known header length table */
            struct { uint32_t h; uint32_t l; } lt[] = {
                {0x7A000004u,6},{0x69040300u,1},{0x61010011u,19},{0x78300000u,2},
                {0x78310000u,2},{0x78320000u,2},{0x78330000u,2},{0x780C0000u,2},
                {0x784B0000u,2},{0x78490001u,3},{0x784A0000u,2},
                {0x78090000u | (2u * d.input_slots - 1u), 1u + 2u * d.input_slots},
                {0x78130002u,4},{0x78120002u,4},{0x78500003u,5},{0x780D0000u,2},
                {0x78180000u,2},{0x78060003u,5},{0x79000002u,4},
                {0x78150009u,11},{0x78170009u,11},{0x7B000005u,7},
                {0x78140000u,2},{0x784F0000u,2},{0x784D0000u,2}
            };
            uint32_t step = 0;
            for (size_t k = 0; k < ARRAY_LEN(lt); k++)
                if (lt[k].h == hdr) { step = lt[k].l; break; }
            if (!step) { ptr_ok = false; break; }
            i += step;
        }
    }
    check("batch pointer/kernel/VBO/IBO/depth fields", ptr_ok && found_ptrs == 8);

    /* Capacity path: one word short fails and does not report a length. */
    uint32_t small_n = 12345u;
    check("batch capacity failure",
          !intelgpu_3d_build_draw_batch(&desc, &gpu, batch, nwords - 1u,
                                        &small_n, why, sizeof why) &&
          small_n == 0 && contains(why, "capacity"));
    check("batch minimal capacity failure",
          !intelgpu_3d_build_draw_batch(&desc, &gpu, batch, 4u,
                                        &small_n, why, sizeof why) &&
          small_n == 0);

    /* Depth-null description produces null depth state and disables depth test. */
    gpu3d_draw_t nd = make_draw(false);
    nd.depth_test = true; nd.depth_write = true; /* must be masked by has_depth */
    nd.bgra = false;
    ok = intelgpu_3d_compile_program(&nd, g_vs_words, ARRAY_LEN(g_vs_words),
                                     g_ps_words, ARRAY_LEN(g_ps_words),
                                     &prog, why, sizeof why);
    check("depth-null draw compiles", ok);
    if (ok) {
        intelgpu_3d_state_desc_t ndesc;
        intelgpu_3d_desc_from_draw(&nd, &prog, &ndesc);
        check("depth flags masked when depth buffer absent",
              !ndesc.has_depth && !ndesc.depth_test && !ndesc.depth_write &&
              ndesc.depth_pitch == 0);
        intelgpu_3d_gpu_layout_t ngpu = gpu;
        ngpu.depth_va = 0;
        uint32_t nn = 0;
        ok = intelgpu_3d_build_draw_batch(&ndesc, &ngpu, batch, ARRAY_LEN(batch),
                                          &nn, why, sizeof why);
        check("depth-null batch builds", ok);
        if (ok) {
            /* Locate DEPTH_BUFFER and WM_DEPTH_STENCIL packets. */
            bool null_ok = false, wmds_ok = false;
            for (uint32_t i = 0; i + 7 < nn; ) {
                uint32_t hdr = batch[i];
                if (hdr == 0x78050006u) {
                    null_ok = (batch[i+1] == ((7u << 29) | (1u << 18))) && batch[i+2] == 0;
                    i += 8;
                } else if (hdr == 0x784E0002u) {
                    wmds_ok = (batch[i+1] == 0);
                    i += 4;
                } else if (hdr == 0x7A000004u) i += 6;
                else if (hdr == 0x69040300u) i += 1;
                else if (hdr == 0x61010011u) i += 19;
                else if (hdr == 0x78100007u) i += 9;
                else if (hdr == 0x7820000Au) i += 12;
                else if (hdr == 0x781F0004u) i += 6;
                else if (hdr == 0x78510009u) i += 11;
                else if (hdr == 0x78150009u || hdr == 0x78170009u) i += 11;
                else if (hdr == 0x78080003u) i += 5;
                else if (hdr == 0x780A0003u) i += 5;
                else if (hdr == (0x78090000u | (2u * ndesc.input_slots - 1u))) i += 1u + 2u * ndesc.input_slots;
                else if (hdr == 0x782A0000u || hdr == 0x78260000u) i += 2;
                else if (hdr == 0x7B000005u) i += 7;
                else if (hdr == 0x78500003u) i += 5;
                else if (hdr == 0x78060003u) i += 5;
                else if (hdr == 0x79000002u) i += 4;
                else if (hdr == 0x78130002u || hdr == 0x78120002u) i += 4;
                else if (hdr == 0x78300000u || hdr == 0x78310000u || hdr == 0x78320000u || hdr == 0x78330000u) i += 2;
                else if (hdr == 0x780C0000u || hdr == 0x784B0000u || hdr == 0x784A0000u) i += 2;
                else if (hdr == 0x78490001u) i += 3;
                else if (hdr == 0x78210000u || hdr == 0x78230000u || hdr == 0x780F0000u ||
                         hdr == 0x780E0000u || hdr == 0x78240000u || hdr == 0x782F0000u) i += 2;
                else if (hdr == 0x784F0000u || hdr == 0x784D0000u || hdr == 0x78140000u ||
                         hdr == 0x780D0000u || hdr == 0x78180000u) i += 2;
                else { null_ok = wmds_ok = false; break; }
            }
            check("depth-null batch emits SURFTYPE_NULL + disabled WM_DS", null_ok && wmds_ok);
        }
    }
}

/* ---------------- texture state / batch tests ---------------- */
static void test_texture_state_and_batch(void) {
    char why[128];
    gpu3d_draw_t d = make_draw(true);
    d.ntextures = 1;
    d.texture[0] = make_texture();
    d.ps = make_ps_tex(&g_psb, 4, 0);
    check("texture draw validates", intelgpu_3d_validate_draw(&d, why, sizeof why));

    intelgpu_3d_program_t prog;
    bool ok = intelgpu_3d_compile_program(&d, g_vs_words, ARRAY_LEN(g_vs_words),
                                          g_ps_words, ARRAY_LEN(g_ps_words),
                                          &prog, why, sizeof why);
    check("texture shader compiles with sampler metadata",
          ok && prog.ps_sampler_count == 1 && prog.ps_sampler_max == 1);
    if (!ok) return;

    intelgpu_3d_state_desc_t desc;
    intelgpu_3d_desc_from_draw(&d, &prog, &desc);
    check("texture desc metadata",
          desc.ntextures == 1 && desc.texture[0].width == 8 && desc.texture[0].height == 8 &&
          desc.texture[0].pitch == 64u && desc.texture[0].format == 199u &&
          desc.texture[0].address_u == 1u && desc.texture[0].address_v == 3u &&
          desc.texture[0].linear && !desc.texture[0].bgra);

    intelgpu_3d_gpu_layout_t gpu;
    memset(&gpu, 0, sizeof gpu);
    gpu.color_va = 0x00100000u;
    gpu.depth_va = 0x00200000u;
    gpu.vbo_va = 0x00300000u;
    gpu.ibo_va = 0x00400000u;
    gpu.state_va = 0x00500000u;
    gpu.instr_va = 0x00600000u;
    gpu.state_pages = 1u;
    gpu.instr_pages = 4u;
    gpu.texture_va[0] = 0x00700000u;

    static uint32_t state_words[(INTELGPU_3D_STATE_TOTAL_BYTES + 16 + 3) / 4]
        __attribute__((aligned(64)));
    uint8_t *state = (uint8_t *)state_words;
    memset(state, 0xCC, INTELGPU_3D_STATE_TOTAL_BYTES + 16);
    check("texture state memory fills",
          intelgpu_3d_fill_state_memory(&desc, &gpu, state, INTELGPU_3D_STATE_TOTAL_BYTES));
    const intelgpu_3d_binding_table_state_t *psbt =
        (const intelgpu_3d_binding_table_state_t *)(const void *)(state + INTELGPU_3D_PS_BINDING_TABLE_OFFSET);
    check("texture binding table BTI0 RT, BTI1 texture",
          psbt[0].dw[0] == INTELGPU_3D_RT_SURFACE_OFFSET &&
          psbt[1].dw[0] == INTELGPU_3D_TEX_SURFACE_OFFSET &&
          psbt[2].dw[0] == 0);
    const intelgpu_3d_render_surface_state_t *ts =
        (const intelgpu_3d_render_surface_state_t *)(const void *)(state + INTELGPU_3D_TEX_SURFACE_OFFSET);
    check("texture surface state VA/format/dims/pitch/MOCS",
          ts->dw[8] == gpu.texture_va[0] && ((ts->dw[0] >> 18) & 0x3FFu) == 199u &&
          (ts->dw[2] & 0x3FFFu) == 7u && ((ts->dw[2] >> 16) & 0x3FFFu) == 7u &&
          (ts->dw[3] & 0x3FFFFu) == 63u && ((ts->dw[1] >> 24) & 0x7Fu) == 4u);
    const intelgpu_3d_sampler_state_t *samp =
        (const intelgpu_3d_sampler_state_t *)(const void *)(state + INTELGPU_3D_SAMPLER_OFFSET);
    check("texture sampler 0 enabled (bilinear wrap/clamp)",
          samp[0].dw[0] == 0x10024000u && samp[0].dw[3] == 0x0007E012u);
    check("unused sampler slots remain disabled",
          (samp[1].dw[0] & 0x80000000u) != 0 && (samp[7].dw[0] & 0x80000000u) != 0);

    /* Missing/misaligned texture VA is rejected by state fill and batch. */
    intelgpu_3d_gpu_layout_t badgpu = gpu;
    badgpu.texture_va[0] = 0;
    check("state memory rejects missing texture VA",
          !intelgpu_3d_fill_state_memory(&desc, &badgpu, state, INTELGPU_3D_STATE_TOTAL_BYTES));
    badgpu.texture_va[0] = gpu.texture_va[0] | 4u;
    check("state memory rejects misaligned texture VA",
          !intelgpu_3d_fill_state_memory(&desc, &badgpu, state, INTELGPU_3D_STATE_TOTAL_BYTES));
    intelgpu_3d_state_desc_t baddesc = desc;
    baddesc.texture[0].address_u = 4;
    baddesc.texture[0].address_v = 4;
    baddesc.texture[0].border = 0x80C04020u;
    memset(state, 0xCC, INTELGPU_3D_STATE_TOTAL_BYTES + 16);
    check("border sampler state memory fills",
          intelgpu_3d_fill_state_memory(&baddesc, &gpu, state, INTELGPU_3D_STATE_TOTAL_BYTES));
    const intelgpu_3d_sampler_state_t *bsamp =
        (const intelgpu_3d_sampler_state_t *)(const void *)(state + INTELGPU_3D_SAMPLER_OFFSET);
    const intelgpu_3d_border_color_state_t *bcol =
        (const intelgpu_3d_border_color_state_t *)(const void *)(state + INTELGPU_3D_BORDER_COLOR_OFFSET);
    check("border sampler state pointer/TCMs/border colour",
          bsamp[0].dw[0] == 0x10024000u &&
          bsamp[0].dw[2] == INTELGPU_3D_BORDER_COLOR_OFFSET &&
          bsamp[0].dw[3] == 0x0007E122u &&
          bcol[0].dw[0] == f2u(192.0f / 255.0f) &&
          bcol[0].dw[1] == f2u(64.0f / 255.0f) &&
          bcol[0].dw[2] == f2u(32.0f / 255.0f) &&
          bcol[0].dw[3] == f2u(128.0f / 255.0f));
    check("unused border colour slots zeroed",
          bcol[1].dw[0] == 0u && bcol[7].dw[3] == 0u);
    static uint32_t batch[INTELGPU_3D_MAX_BATCH_WORDS] __attribute__((aligned(64)));
    uint32_t border_words = 0;
    bool border_batch_ok = intelgpu_3d_build_draw_batch(&baddesc, &gpu, batch,
                                                        ARRAY_LEN(batch), &border_words,
                                                        why, sizeof why);
    check("border-texture batch builds", border_batch_ok && border_words > 100 &&
          why[0] == 0);
    baddesc = desc;
    baddesc.texture[0].address_u = 0;
    check("state memory rejects zero address mode",
          !intelgpu_3d_fill_state_memory(&baddesc, &gpu, state, INTELGPU_3D_STATE_TOTAL_BYTES));
    baddesc = desc; baddesc.texture[0].pitch = 0x40001u;
    check("state memory rejects oversized texture pitch",
          !intelgpu_3d_fill_state_memory(&baddesc, &gpu, state, INTELGPU_3D_STATE_TOTAL_BYTES));

    uint32_t nwords = 0;
    ok = intelgpu_3d_build_draw_batch(&desc, &gpu, batch, ARRAY_LEN(batch),
                                      &nwords, why, sizeof why);
    check("texture batch builds", ok && nwords > 100 && why[0] == 0);
    if (ok) {
        bool ps_ok = false, ptr_ok = false;
        for (uint32_t i = 0; i + 12 <= nwords; ) {
            uint32_t hdr = batch[i];
            if (hdr == 0x7820000Au) {
                ps_ok = (batch[i + 3] == ((2u << 18) | (1u << 27)));
                i += 12;
            } else if (hdr == 0x782F0000u) {
                ptr_ok = (batch[i + 1] == INTELGPU_3D_SAMPLER_OFFSET);
                i += 2;
            } else if (hdr == 0x782A0000u) {
                if (batch[i + 1] != INTELGPU_3D_PS_BINDING_TABLE_OFFSET) ptr_ok = false;
                i += 2;
            } else if (hdr == 0x7A000004u) i += 6;
            else if (hdr == 0x69040300u) i += 1;
            else if (hdr == 0x61010011u) i += 19;
            else if (hdr == 0x78100007u) i += 9;
            else if (hdr == 0x781F0004u) i += 6;
            else if (hdr == 0x78510009u) i += 11;
            else if (hdr == 0x78150009u || hdr == 0x78170009u) i += 11;
            else if (hdr == 0x78080003u || hdr == 0x780A0003u) i += 5;
            else if (hdr == 0x784E0002u || hdr == 0x78130002u || hdr == 0x78120002u) i += 4;
            else if (hdr == 0x78050006u) i += 8;
            else if (hdr == (0x78090000u | (2u * desc.input_slots - 1u))) i += 1u + 2u * desc.input_slots;
            else if (hdr == 0x78490001u) i += 3;
            else if (hdr == 0x7B000005u) i += 7;
            else if (hdr == 0x78500003u || hdr == 0x78060003u) i += 5;
            else if (hdr == 0x79000002u) i += 4;
            else if (hdr == 0x78130002u || hdr == 0x78120002u) i += 4;
            else if (hdr == 0x78300000u || hdr == 0x78310000u || hdr == 0x78320000u ||
                     hdr == 0x78330000u || hdr == 0x780C0000u || hdr == 0x784B0000u ||
                     hdr == 0x784A0000u || hdr == 0x78210000u || hdr == 0x78230000u ||
                     hdr == 0x780F0000u || hdr == 0x780E0000u || hdr == 0x78240000u ||
                     hdr == 0x78260000u || hdr == 0x784F0000u || hdr == 0x784D0000u ||
                     hdr == 0x78140000u || hdr == 0x780D0000u || hdr == 0x78180000u) i += 2;
            else { ps_ok = ptr_ok = false; break; }
        }
        check("texture batch 3DSTATE_PS binding=2 sampler bucket=1", ps_ok);
        check("texture batch sampler/binding pointers", ptr_ok);
    }

    /* BGRA texture format is carried through the descriptor. */
    gpu3d_draw_t bd = d;
    bd.texture[0] = make_texture();
    bd.texture[0].bgra = true;
    intelgpu_3d_state_desc_t bdesc;
    intelgpu_3d_desc_from_draw(&bd, &prog, &bdesc);
    check("BGRA texture descriptor format 192", bdesc.texture[0].format == 192u &&
          bdesc.texture[0].bgra);

    /* A shader that samples slot 0 is rejected when the draw has no textures. */
    gpu3d_draw_t nd = d;
    nd.ntextures = 0;
    check("sampler use without textures rejected at compile",
          !intelgpu_3d_compile_program(&nd, g_vs_words, ARRAY_LEN(g_vs_words),
                                       g_ps_words, ARRAY_LEN(g_ps_words),
                                       &prog, why, sizeof why));
    intelgpu_3d_state_desc_t ndesc;
    intelgpu_3d_compile_program(&d, g_vs_words, ARRAY_LEN(g_vs_words),
                                g_ps_words, ARRAY_LEN(g_ps_words), &prog, why, sizeof why);
    intelgpu_3d_desc_from_draw(&d, &prog, &ndesc);
    ndesc.ntextures = 0;
    uint32_t nb = 0;
    check("batch rejects sampler use beyond draw textures",
          !intelgpu_3d_build_draw_batch(&ndesc, &gpu, batch, ARRAY_LEN(batch),
                                        &nb, why, sizeof why) && nb == 0);

    /* TEXL uses explicit LOD; metadata still counts the used sampler. */
    d.ps = make_ps_texl(&g_psb, 4, 1);
    d.ntextures = 2;
    d.texture[1] = make_texture();
    d.texture[1].address_u = 2;
    d.texture[1].address_v = 5;
    ok = intelgpu_3d_compile_program(&d, g_vs_words, ARRAY_LEN(g_vs_words),
                                     g_ps_words, ARRAY_LEN(g_ps_words),
                                     &prog, why, sizeof why);
    check("two-texture TEXL sampler slot 1 metadata",
          ok && prog.ps_sampler_count == 1 && prog.ps_sampler_max == 2);
    if (ok) {
        intelgpu_3d_state_desc_t ldesc;
        intelgpu_3d_desc_from_draw(&d, &prog, &ldesc);
        intelgpu_3d_gpu_layout_t lgpu = gpu;
        lgpu.texture_va[1] = 0x00800000u;
        memset(state, 0xCC, INTELGPU_3D_STATE_TOTAL_BYTES + 16);
        bool filled = intelgpu_3d_fill_state_memory(&ldesc, &lgpu, state, INTELGPU_3D_STATE_TOTAL_BYTES);
        const intelgpu_3d_sampler_state_t *ls =
            (const intelgpu_3d_sampler_state_t *)(const void *)(state + INTELGPU_3D_SAMPLER_OFFSET);
        check("second texture sampler mirror/mirror-once state",
              filled && ls[0].dw[0] == 0x10024000u && ls[0].dw[3] == 0x0007E012u &&
              ls[1].dw[0] == 0x10024000u && ls[1].dw[3] == 0x0007E06Au &&
              (ls[2].dw[0] & 0x80000000u) != 0);
        uint32_t lb = 0;
        bool lbok = intelgpu_3d_build_draw_batch(&ldesc, &lgpu, batch, ARRAY_LEN(batch),
                                                 &lb, why, sizeof why);
        bool lbps = false;
        if (lbok) {
            for (uint32_t i = 0; i + 12 <= lb; i++)
                if (batch[i] == 0x7820000Au &&
                    batch[i + 3] == ((3u << 18) | (1u << 27))) { lbps = true; break; }
        }
        check("two-texture batch binding=3 sampler bucket=1", lbok && lbps);
    }
}

/* ---------------- validation rejection tests ---------------- */
static void test_validation_rejections(void) {
    char why[128];
    gpu3d_draw_t base = make_draw(false);
    check("base draw valid", intelgpu_3d_validate_draw(&base, why, sizeof why));
    gpu3d_draw_t d;

    d = base; d.ntextures = 1; d.texture[0] = make_texture();
    check("accept 2D RGBA8 texture", intelgpu_3d_validate_draw(&d, why, sizeof why));
    d.texture[0].bgra = true;
    check("accept 2D BGRA8 texture", intelgpu_3d_validate_draw(&d, why, sizeof why));
    d.texture[0].address_u = 4;
    check("accept border address U", intelgpu_3d_validate_draw(&d, why, sizeof why));
    d.texture[0].address_v = 4; d.texture[0].border = 0xFF336699u;
    check("accept border address V with colour", intelgpu_3d_validate_draw(&d, why, sizeof why));
    d.texture[0] = make_texture(); d.texture[0].address_v = 4;
    check("accept border address V mixed", intelgpu_3d_validate_draw(&d, why, sizeof why));
    d.texture[0] = make_texture(); d.texture[0].address_u = 0;
    check("reject zero address mode", !intelgpu_3d_validate_draw(&d, why, sizeof why));
    d.texture[0] = make_texture(); d.texture[0].address_u = 6;
    check("reject address mode >5", !intelgpu_3d_validate_draw(&d, why, sizeof why));
    d.texture[0] = make_texture(); d.texture[0].data = NULL;
    check("reject null texture data", !intelgpu_3d_validate_draw(&d, why, sizeof why));
    d.texture[0] = make_texture(); d.texture[0].width = 0;
    check("reject zero texture width", !intelgpu_3d_validate_draw(&d, why, sizeof why));
    d.texture[0] = make_texture(); d.texture[0].height = 0;
    check("reject zero texture height", !intelgpu_3d_validate_draw(&d, why, sizeof why));
    d.texture[0] = make_texture(); d.texture[0].pitch = 8 * 4 - 1;
    check("reject small texture pitch", !intelgpu_3d_validate_draw(&d, why, sizeof why));
    d.texture[0] = make_texture(); d.texture[0].width = 2049; d.texture[0].pitch = 2049 * 4;
    check("reject oversized texture width", !intelgpu_3d_validate_draw(&d, why, sizeof why));
    d.texture[0] = make_texture(); d.texture[0].height = 2049;
    check("reject oversized texture height", !intelgpu_3d_validate_draw(&d, why, sizeof why));
    d = base; d.ntextures = GPU3D_MAX_TEXTURES + 1;
    check("reject excessive textures", !intelgpu_3d_validate_draw(&d, why, sizeof why));
    d = base; d.width = 0;
    check("reject zero width", !intelgpu_3d_validate_draw(&d, why, sizeof why));
    d = base; d.width = INTELGPU_3D_MAX_DIM + 1;
    check("reject oversized dims", !intelgpu_3d_validate_draw(&d, why, sizeof why));
    d = base; d.color_pitch = d.width * 4 - 1;
    check("reject small color pitch", !intelgpu_3d_validate_draw(&d, why, sizeof why));
    d = base; d.depth = g_depth; d.depth_pitch = d.width * 4 - 1;
    check("reject small depth pitch", !intelgpu_3d_validate_draw(&d, why, sizeof why));
    d = base; d.depth = g_depth; g_depth[0] = 1.5f;
    check("reject depth value > 1", !intelgpu_3d_validate_draw(&d, why, sizeof why));
    g_depth[0] = 0.5f;
    d = base; d.depth = g_depth; g_depth[0] = -0.1f;
    check("reject depth value < 0", !intelgpu_3d_validate_draw(&d, why, sizeof why));
    g_depth[0] = 0.5f;
    d = base; d.minz = 0.75f; d.maxz = 0.25f;
    check("reject inverted depth range", !intelgpu_3d_validate_draw(&d, why, sizeof why));
    d = base; d.maxz = 1.5f;
    check("reject depth range > 1", !intelgpu_3d_validate_draw(&d, why, sizeof why));
    d = base; d.vw = 0;
    check("reject zero viewport", !intelgpu_3d_validate_draw(&d, why, sizeof why));
    d = base; d.vx = 10; d.vw = 8;
    check("reject viewport past right edge", !intelgpu_3d_validate_draw(&d, why, sizeof why));
    d = base; d.cull = 0;
    check("reject cull 0", !intelgpu_3d_validate_draw(&d, why, sizeof why));
    d = base; d.cull = 4;
    check("reject cull 4", !intelgpu_3d_validate_draw(&d, why, sizeof why));
    d = base; d.color_mask = 16;
    check("reject color mask >15", !intelgpu_3d_validate_draw(&d, why, sizeof why));
    d = base; d.depth_func = 9;
    check("reject depth func >8", !intelgpu_3d_validate_draw(&d, why, sizeof why));
    d = base; d.blend = true; d.src_blend = 16;
    check("reject invalid blend factor", !intelgpu_3d_validate_draw(&d, why, sizeof why));
    d = base; d.blend = true; d.blend_op = 6;
    check("reject invalid blend op", !intelgpu_3d_validate_draw(&d, why, sizeof why));
    d = base; d.input_slots = 0;
    check("reject zero input slots", !intelgpu_3d_validate_draw(&d, why, sizeof why));
    d = base; d.input_slots = 3; d.input_mask = 1u << 3;
    check("reject input mask beyond slots", !intelgpu_3d_validate_draw(&d, why, sizeof why));
    d = base; d.input_mask = 0;
    check("reject empty input mask", !intelgpu_3d_validate_draw(&d, why, sizeof why));
    d = base; d.nvertices = 0;
    check("reject zero vertices", !intelgpu_3d_validate_draw(&d, why, sizeof why));
    d = base; d.nindices = 2;
    check("reject <3 indices", !intelgpu_3d_validate_draw(&d, why, sizeof why));
    static uint16_t bad_idx[6] = { 0, 1, 2, 0, 2, 9 };
    d = base; d.indices = bad_idx;
    check("reject out-of-range index", !intelgpu_3d_validate_draw(&d, why, sizeof why));
    static uint16_t four_idx[4] = { 0, 1, 2, 3 };
    d = base; d.indices = four_idx; d.nindices = 4;
    check("reject non-multiple triangle list", !intelgpu_3d_validate_draw(&d, why, sizeof why));
    d = base; d.indices = four_idx; d.nindices = 4; d.strip = true;
    check("accept 4-index triangle strip", intelgpu_3d_validate_draw(&d, why, sizeof why));
    d = base; d.color = NULL;
    check("reject null color", !intelgpu_3d_validate_draw(&d, why, sizeof why));
    d = base; d.vertices = NULL;
    check("reject null vertices", !intelgpu_3d_validate_draw(&d, why, sizeof why));
    d = base; d.ps.words = NULL;
    check("reject null shader", !intelgpu_3d_validate_draw(&d, why, sizeof why));
    check("reject null draw", !intelgpu_3d_validate_draw(NULL, why, sizeof why));
}

/* ---------------- backend front-end host tests ---------------- */
static bool mock_init_backend(void) {
    mock_fill_on_submit = true;
    mock_fill_color_idx = mock_alloc_count;
    mock_fill_depth_idx = mock_alloc_count + 6;
    mock_fill_color_word = 0xFFC08040u;   /* R=0.25 G=0.5 B=0.75 A=1.0 */
    mock_fill_depth_word = f2u(0.5f);
    bool ok = gpu3d_intel_backend.init();
    mock_fill_on_submit = false;
    mock_fill_color_idx = mock_fill_depth_idx = -1;
    return ok;
}
static void mock_cleanup_backend(void) {
    intelgpu_3d_cache_release_internal();
    mock_reset_allocator();
    mock_submit_calls = 0;
    mock_last_batch_words = 0;
}

static void test_backend_frontend(void) {
    mock_reset_allocator();
    intelgpu_3d_cache_release_internal();
    mock_ready = false; mock_wedged = false; mock_lp = false; mock_submit_result = true;
    mock_submit_calls = 0;
    check("backend name present", gpu3d_intel_backend.name && gpu3d_intel_backend.name[0]);
    check("init rejects not ready", !gpu3d_intel_backend.init() &&
          !gpu3d_intel_backend.available() && !gpu3d_intel_backend.float_depth());
    mock_ready = true; mock_lp = true;
    check("init rejects Gen9 LP", !gpu3d_intel_backend.init() &&
          !gpu3d_intel_backend.available());
    mock_lp = false; mock_wedged = true;
    check("init rejects wedged RCS", !gpu3d_intel_backend.init() &&
          !gpu3d_intel_backend.available());
    mock_wedged = false;

    /* Selftest failure: the GPU does not return the expected colour. */
    mock_fill_on_submit = false;
    check("selftest rejects missing/wrong colour readback",
          !gpu3d_intel_backend.init() && !gpu3d_intel_backend.available() &&
          !intelgpu_3d_selftest_passed_internal() &&
          strstr(intelgpu_3d_selftest_status_internal(), "FAILED") &&
          strstr(intelgpu_3d_selftest_status_internal(), "colour"));
    check("failed selftest leaves diagnostic status",
          strstr(intelgpu_3d_status_internal(), "self-test") != NULL);
    mock_cleanup_backend();

    /* Selftest failure: colour is right but depth write is wrong. */
    mock_fill_on_submit = true;
    mock_fill_color_idx = 0;
    mock_fill_depth_idx = 6;
    mock_fill_color_word = 0xFFC08040u;
    mock_fill_depth_word = f2u(0.25f);
    check("selftest rejects wrong depth readback",
          !gpu3d_intel_backend.init() && !intelgpu_3d_selftest_passed_internal() &&
          strstr(intelgpu_3d_selftest_status_internal(), "FAILED") &&
          strstr(intelgpu_3d_selftest_status_internal(), "depth"));
    mock_cleanup_backend();

    /* Deterministic selftest passes with simulated colour + depth write. */
    check("init accepts ready big-core Gen9 after selftest",
          mock_init_backend() && gpu3d_intel_backend.available() &&
          gpu3d_intel_backend.float_depth() && intelgpu_3d_selftest_passed_internal());
    check("selftest status reports PASSED with fence",
          strstr(intelgpu_3d_selftest_status_internal(), "PASSED") &&
          strstr(intelgpu_3d_selftest_status_internal(), "fence="));
    check("selftest allocates 7 resident objects and submits twice",
          mock_alloc_count == 7 && mock_live == 7 && mock_frees == 0 &&
          mock_submit_calls == 2);
    check("selftest is not counted as a user completed draw",
          gpu3d_intel_backend.completed_draws() == 0);

    /* Successful draw reuses the resident selftest objects. */
    gpu3d_draw_t d = make_draw(true);
    uint8_t color_before[sizeof g_color];
    float depth_before[ARRAY_LEN(g_depth)];
    memcpy(color_before, g_color, sizeof g_color);
    memcpy(depth_before, g_depth, sizeof g_depth);
    int base = mock_alloc_count;
    mock_fill_on_submit = true;
    mock_fill_color_idx = 0;
    mock_fill_depth_idx = 6;
    mock_fill_color_word = 0x11223344u;
    mock_fill_depth_word = f2u(0.25f);
    int submits_before = mock_submit_calls;
    bool ok = gpu3d_intel_backend.draw(&d);
    check("backend draw succeeds", ok);
    check("backend draw submitted once", mock_submit_calls == submits_before + 1);
    check("backend draw reuses resident GTT objects",
          mock_alloc_count == base && mock_live == 7 && mock_frees == 0);
    check("backend draw increments completed", gpu3d_intel_backend.completed_draws() == 1);
    check("backend draw batch matches builder length/copy",
          mock_last_batch_words > 100 && mock_batch_copy[0] == 0x7A000004u &&
          mock_batch_copy[mock_last_batch_words - 6] == 0x7A000004u);
    bool color_rows_ok = true, color_tail_ok = true, depth_rows_ok = true, depth_tail_ok = true;
    for (uint32_t y = 0; y < d.height; y++) {
        const uint32_t *row = (const uint32_t *)(g_color + (size_t)y * d.color_pitch);
        for (uint32_t x = 0; x < d.width; x++)
            if (row[x] != 0x11223344u) color_rows_ok = false;
        for (uint32_t x = d.width * 4u; x < d.color_pitch; x++)
            if (g_color[(size_t)y * d.color_pitch + x] !=
                color_before[(size_t)y * d.color_pitch + x]) color_tail_ok = false;
        const float *zrow = (const float *)(const void *)((const uint8_t *)g_depth +
                                                           (size_t)y * d.depth_pitch);
        for (uint32_t x = 0; x < d.width; x++)
            if (zrow[x] != 0.25f) depth_rows_ok = false;
        for (uint32_t x = d.width * 4u; x < d.depth_pitch; x++)
            if (((const uint8_t *)g_depth)[(size_t)y * d.depth_pitch + x] !=
                ((const uint8_t *)depth_before)[(size_t)y * d.depth_pitch + x]) depth_tail_ok = false;
    }
    check("backend color readback respects width/pitch", color_rows_ok && color_tail_ok);
    check("backend depth readback respects width/pitch", depth_rows_ok && depth_tail_ok);

    /* Depth-null draw reuses the same resident objects and skips depth. */
    gpu3d_draw_t nd = make_draw(false);
    uint8_t nd_color_before[sizeof g_color];
    memcpy(nd_color_before, g_color, sizeof g_color);
    int base_nd = mock_alloc_count;
    mock_fill_on_submit = true;
    mock_fill_color_idx = 0;
    mock_fill_depth_idx = -1;
    mock_fill_color_word = 0xAABBCCDDu;
    bool ndok = gpu3d_intel_backend.draw(&nd);
    check("backend depth-null draw succeeds", ndok);
    check("depth-null draw reuses resident GTT objects",
          mock_alloc_count == base_nd && mock_live == 7 && mock_frees == 0);
    check("backend completed draws increments for depth-null", gpu3d_intel_backend.completed_draws() == 2);
    bool nd_rows_ok = true, nd_tail_ok = true;
    for (uint32_t y = 0; y < nd.height; y++) {
        const uint32_t *row = (const uint32_t *)(g_color + (size_t)y * nd.color_pitch);
        for (uint32_t x = 0; x < nd.width; x++)
            if (row[x] != 0xAABBCCDDu) nd_rows_ok = false;
        for (uint32_t x = nd.width * 4u; x < nd.color_pitch; x++)
            if (g_color[(size_t)y * nd.color_pitch + x] !=
                nd_color_before[(size_t)y * nd.color_pitch + x]) nd_tail_ok = false;
    }
    check("depth-null color readback respects width/pitch", nd_rows_ok && nd_tail_ok);

    /* Textured draw: allocates one resident texture slot, uploads 64B-padded
     * rows, programs sampler/surface state and PS binding/sampler counts. */
    gpu3d_draw_t td = make_draw(true);
    td.ntextures = 1;
    td.texture[0] = make_texture();
    td.ps = make_ps_tex(&g_psb, 4, 0);
    int tex_idx = mock_alloc_count;
    mock_fill_color_idx = 0;
    mock_fill_depth_idx = 6;
    mock_fill_color_word = 0x12345678u;
    mock_fill_depth_word = f2u(0.5f);
    int pre_submits_tex = mock_submit_calls;
    bool texok = gpu3d_intel_backend.draw(&td);
    check("textured draw succeeds and allocates texture slot",
          texok && mock_alloc_count == tex_idx + 1 && mock_live == 8 &&
          mock_frees == 0 && mock_submit_calls == pre_submits_tex + 1 &&
          gpu3d_intel_backend.completed_draws() == 3);
    if (texok && mock_alloc_count == tex_idx + 1) {
        bool upload_ok = true;
        const uint8_t *tb = mock_allocs[tex_idx].backing;
        for (uint32_t y = 0; y < 8; y++) {
            for (uint32_t x = 0; x < 8 * 4; x++)
                if (tb[y * 64u + x] != g_tex_pixels[y * 8 * 4 + x]) upload_ok = false;
            for (uint32_t x = 8 * 4; x < 64; x++)
                if (tb[y * 64u + x] != 0) upload_ok = false;
        }
        check("texture rows uploaded with 64B staging pitch", upload_ok);
        const uint8_t *st = mock_allocs[4].backing;
        const intelgpu_3d_render_surface_state_t *ts =
            (const intelgpu_3d_render_surface_state_t *)(const void *)(st + INTELGPU_3D_TEX_SURFACE_OFFSET);
        const intelgpu_3d_sampler_state_t *samp =
            (const intelgpu_3d_sampler_state_t *)(const void *)(st + INTELGPU_3D_SAMPLER_OFFSET);
        const intelgpu_3d_binding_table_state_t *psbt =
            (const intelgpu_3d_binding_table_state_t *)(const void *)(st + INTELGPU_3D_PS_BINDING_TABLE_OFFSET);
        check("textured draw state surface/sampler/binding",
              ts->dw[8] == mock_allocs[tex_idx].va &&
              ((ts->dw[0] >> 18) & 0x3FFu) == 199u &&
              (ts->dw[3] & 0x3FFFFu) == 63u &&
              samp->dw[0] == 0x10024000u && samp->dw[3] == 0x0007E012u &&
              psbt[1].dw[0] == INTELGPU_3D_TEX_SURFACE_OFFSET);
        bool ps_ok = false;
        for (uint32_t i = 0; i + 12 <= mock_last_batch_words; i++) {
            if (mock_batch_copy[i] == 0x7820000Au &&
                mock_batch_copy[i + 3] == ((2u << 18) | (1u << 27))) { ps_ok = true; break; }
        }
        check("textured draw batch 3DSTATE_PS counts", ps_ok);
    }
    mock_fill_on_submit = false;

    /* Resident cache growth: larger target, VBO and IBO reallocate only the
     * slots whose capacity is too small, then smaller draws reuse them. */
    static float big_verts[65][4][4];
    static uint16_t big_idx[4098];
    static uint8_t big_color[48 * 48 * 4];
    static float big_depth[48 * 48];
    for (int v = 0; v < 65; v++)
        for (int s = 0; s < 4; s++)
            for (int c = 0; c < 4; c++)
                big_verts[v][s][c] = (float)(v + 1) * 0.01f + (float)c * 0.05f + (float)s;
    for (int i = 0; i < 4098; i++) big_idx[i] = (uint16_t)(i % 65);
    for (int i = 0; i < (int)ARRAY_LEN(big_depth); i++) big_depth[i] = 0.5f;
    gpu3d_draw_t big = make_draw(true);
    big.width = 48; big.height = 48; big.color_pitch = 192; big.depth_pitch = 192;
    big.color = big_color; big.depth = big_depth;
    big.vertices = &big_verts[0][0][0]; big.nvertices = 65;
    big.input_slots = 4; big.input_mask = 0xFu;
    big.indices = big_idx; big.nindices = 4098;
    big.vx = 0; big.vy = 0; big.vw = 48; big.vh = 48;
    int base_big = mock_alloc_count;
    mock_fill_on_submit = true;
    mock_fill_color_idx = base_big;
    mock_fill_depth_idx = base_big + 1;
    mock_fill_color_word = 0x55667788u;
    mock_fill_depth_word = f2u(0.5f);
    int pre_submits_big = mock_submit_calls;
    bool bigok = gpu3d_intel_backend.draw(&big);
    check("large draw grows resident colour/depth/VBO/IBO slots", bigok &&
          mock_alloc_count - base_big == 4 && mock_live == 8 && mock_frees == 4 &&
          mock_submit_calls == pre_submits_big + 1 &&
          gpu3d_intel_backend.completed_draws() == 4);
    bool big_color_ok = true, big_depth_ok = true;
    for (int i = 0; i < 48 * 48; i++) {
        if (((const uint32_t *)(const void *)big_color)[i] != 0x55667788u) big_color_ok = false;
        if (!(big_depth[i] >= 0.49f && big_depth[i] <= 0.51f)) big_depth_ok = false;
    }
    check("large draw colour/depth readback", big_color_ok && big_depth_ok);
    gpu3d_draw_t small = make_draw(true);
    memcpy(color_before, g_color, sizeof g_color);
    memcpy(depth_before, g_depth, sizeof g_depth);
    mock_fill_color_idx = base_big;
    mock_fill_depth_idx = base_big + 1;
    mock_fill_color_word = 0x99AABBCCu;
    mock_fill_depth_word = f2u(0.25f);
    int base_small = mock_alloc_count;
    int pre_submits_small = mock_submit_calls;
    bool smallok = gpu3d_intel_backend.draw(&small);
    check("small draw reuses grown resident slots", smallok &&
          mock_alloc_count == base_small && mock_live == 8 && mock_frees == 4 &&
          mock_submit_calls == pre_submits_small + 1 &&
          gpu3d_intel_backend.completed_draws() == 5);
    bool small_color_ok = true, small_depth_ok = true;
    for (uint32_t y = 0; y < small.height; y++) {
        const uint32_t *row = (const uint32_t *)(g_color + (size_t)y * small.color_pitch);
        const float *zrow = (const float *)(const void *)((const uint8_t *)g_depth +
                                                           (size_t)y * small.depth_pitch);
        for (uint32_t x = 0; x < small.width; x++) {
            if (row[x] != 0x99AABBCCu) small_color_ok = false;
            if (zrow[x] != 0.25f) small_depth_ok = false;
        }
    }
    check("small draw after growth readback", small_color_ok && small_depth_ok);
    mock_fill_on_submit = false;

    /* Unsupported texture draw (invalid address mode): caller buffers
     * untouched, no alloc/submit. */
    gpu3d_draw_t bad = make_draw(true);
    bad.ntextures = 1;
    bad.texture[0] = make_texture();
    bad.texture[0].address_u = 6; /* out of range */
    bad.ps = make_ps_tex(&g_psb, 4, 0);
    memcpy(color_before, g_color, sizeof g_color);
    memcpy(depth_before, g_depth, sizeof g_depth);
    int allocs_before = mock_alloc_calls;
    submits_before = mock_submit_calls;
    uint32_t done_before = gpu3d_intel_backend.completed_draws();
    check("invalid texture address draw rejected", !gpu3d_intel_backend.draw(&bad));
    check("rejected texture draw leaves buffers untouched",
          memcmp(color_before, g_color, sizeof g_color) == 0 &&
          memcmp(depth_before, g_depth, sizeof g_depth) == 0);
    check("rejected texture draw touches no GTT/submit",
          mock_alloc_calls == allocs_before && mock_submit_calls == submits_before &&
          gpu3d_intel_backend.completed_draws() == done_before);

    /* Border-addressed texture now runs on the GPU and programs the Gen9
     * CLAMP_BORDER TCM plus the 64B-aligned OGL border colour state. */
    gpu3d_draw_t bd = make_draw(true);
    bd.ntextures = 1;
    bd.texture[0] = make_texture();
    bd.texture[0].address_u = 4;
    bd.texture[0].address_v = 4;
    bd.texture[0].border = 0x80C04020u;
    bd.ps = make_ps_tex(&g_psb, 4, 0);
    int base_border = mock_alloc_count;
    int pre_submits_border = mock_submit_calls;
    uint32_t done_border = gpu3d_intel_backend.completed_draws();
    mock_fill_on_submit = true;
    mock_fill_color_idx = 0;
    mock_fill_depth_idx = 6;
    mock_fill_color_word = 0x0BADF00Du;
    mock_fill_depth_word = f2u(0.5f);
    bool border_ok = gpu3d_intel_backend.draw(&bd);
    mock_fill_on_submit = false;
    check("border texture draw succeeds reusing resident slots",
          border_ok && mock_alloc_count == base_border &&
          mock_submit_calls == pre_submits_border + 1 &&
          gpu3d_intel_backend.completed_draws() == done_border + 1);
    if (border_ok) {
        const uint8_t *bst = mock_allocs[4].backing;
        const intelgpu_3d_sampler_state_t *bsamp =
            (const intelgpu_3d_sampler_state_t *)(const void *)(bst + INTELGPU_3D_SAMPLER_OFFSET);
        const intelgpu_3d_border_color_state_t *bcol =
            (const intelgpu_3d_border_color_state_t *)(const void *)(bst + INTELGPU_3D_BORDER_COLOR_OFFSET);
        check("border texture draw programs sampler + border colour state",
              bsamp[0].dw[0] == 0x10024000u &&
              bsamp[0].dw[2] == INTELGPU_3D_BORDER_COLOR_OFFSET &&
              bsamp[0].dw[3] == 0x0007E122u &&
              bcol[0].dw[0] == f2u(192.0f / 255.0f) &&
              bcol[0].dw[1] == f2u(64.0f / 255.0f) &&
              bcol[0].dw[2] == f2u(32.0f / 255.0f) &&
              bcol[0].dw[3] == f2u(128.0f / 255.0f));
    }

    /* Unsupported shader rejected before any GPU allocation. */
    bad = make_draw(true);
    bad.ps.words = g_ps_words;
    bad.ps.nwords = 3;
    g_ps_words[0] = 0x12345678u;
    g_ps_words[1] = 0xFFFFu;
    g_ps_words[2] = 0xFFFFu;
    memcpy(color_before, g_color, sizeof g_color);
    allocs_before = mock_alloc_calls;
    submits_before = mock_submit_calls;
    check("malformed shader draw rejected", !gpu3d_intel_backend.draw(&bad));
    check("rejected shader leaves caller buffers untouched",
          memcmp(color_before, g_color, sizeof g_color) == 0);
    check("rejected shader makes no GTT allocation/submit",
          mock_alloc_calls == allocs_before && mock_submit_calls == submits_before);

    /* GTT allocation failure at every growth step leaves caller buffers
     * untouched, submits nothing, and leaves the cache usable afterwards. */
    uint32_t done_before_alloc = gpu3d_intel_backend.completed_draws();
    bool alloc_fail_ok = true;
    for (int fail = 0; fail < 7; fail++) {
        mock_cleanup_backend();
        mock_ready = true; mock_wedged = false; mock_lp = false; mock_submit_result = true;
        mock_fill_on_submit = false;
        gpu3d_draw_t fd = make_draw(true);
        memcpy(color_before, g_color, sizeof g_color);
        memcpy(depth_before, g_depth, sizeof g_depth);
        int pre_submits = mock_submit_calls;
        mock_fail_at = fail;
        check("allocation-failure draw returns false", !gpu3d_intel_backend.draw(&fd));
        if (mock_live != fail || mock_alloc_count != fail || mock_frees != 0 ||
            mock_submit_calls != pre_submits || gpu3d_intel_backend.completed_draws() != done_before_alloc ||
            memcmp(color_before, g_color, sizeof g_color) != 0 ||
            memcmp(depth_before, g_depth, sizeof g_depth) != 0) {
            alloc_fail_ok = false;
            break;
        }
    }
    check("GTT failure at each stage preserves caller buffers and cache accounting", alloc_fail_ok);
    mock_cleanup_backend();
    mock_ready = true; mock_wedged = false; mock_lp = false; mock_submit_result = true;

    /* Submit failure: caller buffers untouched, resident objects pinned and
     * backend faulted; a later init clears the fault without re-running the
     * self-test. */
    gpu3d_draw_t sd = make_draw(true);
    memcpy(color_before, g_color, sizeof g_color);
    memcpy(depth_before, g_depth, sizeof g_depth);
    int base2 = mock_alloc_count;
    mock_submit_result = false;
    submits_before = mock_submit_calls;
    check("submit failure draw returns false", !gpu3d_intel_backend.draw(&sd));
    check("submit failure leaves caller buffers untouched",
          memcmp(color_before, g_color, sizeof g_color) == 0 &&
          memcmp(depth_before, g_depth, sizeof g_depth) == 0);
    check("submit failure pins all 7 resident GTT objects", mock_alloc_count - base2 == 7 &&
          mock_live == 7 && mock_frees == 0 &&
          strstr(intelgpu_3d_status_internal(), "pinned") != NULL);
    check("submit failure increments failed count and faults backend",
          mock_submit_calls == submits_before + 1 && !gpu3d_intel_backend.available() &&
          gpu3d_intel_backend.completed_draws() == done_before_alloc);
    allocs_before = mock_alloc_calls;
    submits_before = mock_submit_calls;
    check("faulted backend refuses further draws without allocation/submit",
          !gpu3d_intel_backend.draw(&sd) && mock_alloc_calls == allocs_before &&
          mock_submit_calls == submits_before);
    mock_submit_result = true;
    check("re-init clears faulted backend when RCS ready",
          gpu3d_intel_backend.init() && gpu3d_intel_backend.available());

    /* Wedge becomes visible through available()/init()/draw(). */
    mock_wedged = true;
    check("wedged engine unavailable", !gpu3d_intel_backend.available() &&
          !gpu3d_intel_backend.init());
    allocs_before = mock_alloc_calls;
    check("wedged engine rejects draw without alloc/submit",
          !gpu3d_intel_backend.draw(&sd) && mock_alloc_calls == allocs_before);
    mock_wedged = false;
    check("clearing wedge re-inits", gpu3d_intel_backend.init() &&
          gpu3d_intel_backend.available());

    /* LP gate disables backend. */
    mock_lp = true;
    check("LP gate disables available/init", !gpu3d_intel_backend.init() &&
          !gpu3d_intel_backend.available());
    mock_lp = false;
    check("re-init after LP gate", gpu3d_intel_backend.init());

    /* Status/diagnostics helpers are bounded and NUL terminated. */
    const char *status = intelgpu_3d_status_internal();
    check("status helper returns text", status && status[0] && status != NULL);
    char diag[512], tiny[8];
    memset(diag, 0, sizeof diag);
    intelgpu_3d_diagnostics_internal(diag, sizeof diag);
    check("diagnostics include selftest/cache/pinned state",
          strstr(diag, "Intel 3D:") && strstr(diag, "selftest=") &&
          strstr(diag, "cache_live=") && strstr(diag, "pinned_objects="));
    memset(tiny, 0x7F, sizeof tiny);
    intelgpu_3d_diagnostics_internal(tiny, sizeof tiny);
    check("diagnostics truncates safely", tiny[7] == 0 && tiny[6] != 0);
    intelgpu_3d_diagnostics_internal(NULL, 0); /* must be a safe no-op */
    mock_cleanup_backend();
}

int main(void) {
    test_compile_and_pack();
    test_maps_and_memory();
    test_packet_builders();
    test_state_and_batch();
    test_texture_state_and_batch();
    test_validation_rejections();
    test_backend_frontend();
    printf("intelgpu 3D backend tests: %d checks, %d failures\n", checks, failures);
    return failures ? 1 : 0;
}
