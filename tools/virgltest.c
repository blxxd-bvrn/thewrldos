/* Host checks for the VirtIO GPU virgl 3D backend: real SM3->TGSI
 * translation (flow control, comparisons, TEX/TXL), sampler-state encoding
 * and the full virgl_draw command encoder driven through a mocked
 * virtio-gpu transport. No GPU, QEMU or kernel is involved; passing this
 * suite validates command construction and fail-closed cleanup only. */
#include "kernel.h"
#include "gpu3d.h"
#include "virtgpu.h"

int printf(const char *, ...);
void *malloc(size_t);
void free(void *);
int posix_memalign(void **, size_t, size_t);

/* Host test hooks exported by src/kernel/gpu3d_virgl.c under VIRGL_HOST_TEST. */
bool virgl_test_translate(const uint32_t *words, uint32_t nwords, bool vertex, int vw, int vh,
                          const float (*constants)[4], int nconstants, char *out_text, int out_cap);
int virgl_test_wrap(uint32_t d3d_address);
bool virgl_test_sampler(uint32_t *out, int cap, int *nwords, uint32_t handle, bool linear,
                        uint32_t address_u, uint32_t address_v, uint32_t border);
int virgl_test_ntemps(const uint32_t *words, uint32_t nwords, bool vertex, int vw, int vh,
                      const float (*constants)[4], int nconstants);

static int checks, failures;
static void check(const char *name, bool good) {
    checks++;
    if (!good) { printf("FAIL %s\n", name); failures++; }
}
static uint32_t fbits(float f) { union { float f; uint32_t u; } u; u.f = f; return u.u; }

/* ---------------- kernel/allocator stubs ---------------- */
void *kmalloc(size_t n) { return malloc(n); }
void *kzalloc(size_t n) { void *p = malloc(n); if (p) memset(p, 0, n); return p; }
void kfree(void *p) { free(p); }
void *kmalloc_aligned(size_t n, size_t align) {
    void *p = NULL;
    if (align < sizeof(void *)) align = sizeof(void *);
    if (posix_memalign(&p, align, n)) return NULL;
    return p;
}
void kfree_aligned(void *p) { free(p); }
static char last_log[256];
void klog(const char *fmt, ...) {
    va_list ap; va_start(ap, fmt);
    vsnprintf(last_log, sizeof last_log, fmt, ap);
    va_end(ap);
}

/* ---------------- mocked virtio-gpu transport ---------------- */
#define MAX_RES 512
enum { OBJ_BLEND = 1, OBJ_RASTERIZER = 2, OBJ_SHADER = 4, OBJ_SAMPLER_STATE = 7 };
enum { CCMD_CREATE_OBJECT = 1, CCMD_DESTROY_OBJECT = 3, CCMD_DRAW_VBO = 8 };

typedef struct {
    bool created, attached, ctx, unref;
    uint32_t target, format, bind, w, h, depth, flags;
    uint64_t addr;
    uint32_t len, transfers;
} mres_t;

static mres_t mres[MAX_RES];
static uint32_t next_res_id = 1;
static bool m_avail = true, m_ctx_ok = true, m_fail_create, m_fail_backing, m_fail_ctx_attach;
static bool m_fail_submit, m_fail_up, m_fail_down, m_host_render = true;
static int m_submit_calls, m_transfer_calls, m_create_calls;
static int m_res_created, m_res_unref, m_ctx_attach, m_ctx_detach;
static uint32_t m_cmd[32768], m_cmd_words;
static uint32_t m_cleanup[8192], m_cleanup_words;
static int m_samp_count;
static uint32_t m_samp_handle, m_samp_s0, m_samp_border[4];
static int m_rast_count;
static uint32_t m_rast_s0;
static char m_vs_tgsi[16384], m_ps_tgsi[16384];
static bool m_has_draw;
static uint32_t m_draw_indices, m_draw_prim;
static int m_create_cmds, m_destroy_cmds;
static uint8_t m_color_upload[4096];
static uint32_t m_color_upload_len;

static void mock_reset(void) {
    memset(mres, 0, sizeof mres);
    next_res_id = 1;
    m_avail = m_ctx_ok = true; m_host_render = true;
    m_fail_create = m_fail_backing = m_fail_ctx_attach = false;
    m_fail_submit = m_fail_up = m_fail_down = false;
    m_submit_calls = m_transfer_calls = m_create_calls = 0;
    m_res_created = m_res_unref = m_ctx_attach = m_ctx_detach = 0;
    m_cmd_words = m_cleanup_words = 0;
    m_samp_count = 0; m_samp_handle = 0; m_samp_s0 = 0;
    memset(m_samp_border, 0, sizeof m_samp_border);
    m_rast_count = 0; m_rast_s0 = 0;
    m_vs_tgsi[0] = m_ps_tgsi[0] = 0;
    m_has_draw = false; m_draw_indices = m_draw_prim = 0;
    m_create_cmds = m_destroy_cmds = 0;
    m_color_upload_len = 0;
    last_log[0] = 0;
}

static void copy_shader_text(char *dst, int cap, const uint32_t *words, uint32_t slen) {
    if (!dst || cap <= 0) return;
    dst[0] = 0;
    if (!words || slen <= 1) return;
    size_t n = slen - 1;
    if (n > (size_t)cap - 1) n = (size_t)cap - 1;
    memcpy(dst, words, n);
    dst[n] = 0;
}

static void parse_main_cmds(void) {
    const uint32_t *w = m_cmd;
    uint32_t n = m_cmd_words;
    m_create_cmds = 0;
    m_has_draw = false;
    for (uint32_t i = 0; i < n;) {
        uint32_t h = w[i], cmd = h & 0xFFu, obj = (h >> 8) & 0xFFu, len = h >> 16;
        if (i + 1u + len > n) break;
        if (cmd == CCMD_CREATE_OBJECT) {
            m_create_cmds++;
            const uint32_t *d = w + i + 1;
            if (obj == OBJ_SHADER && len >= 5) {
                uint32_t type = d[1], slen = d[2];
                const uint32_t *text = d + 5;
                if (type == 0) copy_shader_text(m_vs_tgsi, sizeof m_vs_tgsi, text, slen);
                else if (type == 1) copy_shader_text(m_ps_tgsi, sizeof m_ps_tgsi, text, slen);
            } else if (obj == OBJ_SAMPLER_STATE && len == 9) {
                if (m_samp_count == 0) {
                    m_samp_handle = d[0]; m_samp_s0 = d[1];
                    for (int k = 0; k < 4; k++) m_samp_border[k] = d[5 + k];
                }
                m_samp_count++;
            } else if (obj == OBJ_RASTERIZER && len == 9) {
                if (m_rast_count == 0) m_rast_s0 = d[1];
                m_rast_count++;
            }
        } else if (cmd == CCMD_DRAW_VBO && len >= 3) {
            m_has_draw = true;
            m_draw_indices = w[i + 2];
            m_draw_prim = w[i + 3];
        }
        i += 1u + len;
    }
    /* Snapshot the render-target backing as submitted, before the mock host
     * render overwrites it on readback, so upload transposition is checked. */
    m_color_upload_len = 0;
    for (uint32_t id = 1; id < MAX_RES; id++) {
        mres_t *r = &mres[id];
        if (r->created && r->attached && (r->bind & 2u)) {
            const uint8_t *back = (const uint8_t *)(uintptr_t)r->addr;
            uint32_t bytes = r->len;
            if (bytes > sizeof m_color_upload) bytes = (uint32_t)sizeof m_color_upload;
            if (back && bytes) memcpy(m_color_upload, back, bytes);
            m_color_upload_len = bytes;
            break;
        }
    }
}

static void parse_cleanup_cmds(void) {
    const uint32_t *w = m_cleanup;
    uint32_t n = m_cleanup_words;
    m_destroy_cmds = 0;
    for (uint32_t i = 0; i < n;) {
        uint32_t h = w[i], cmd = h & 0xFFu, len = h >> 16;
        if (i + 1u + len > n) break;
        if (cmd == CCMD_DESTROY_OBJECT) m_destroy_cmds++;
        i += 1u + len;
    }
}

bool virtgpu_virgl_available(void) { return m_avail; }
uint32_t virtgpu_alloc_resource_id(void) {
    if (next_res_id >= MAX_RES) return 0;
    return next_res_id++;
}
bool virtgpu_virgl_ctx_create(void) { return m_ctx_ok; }
bool virtgpu_resource_create_3d(uint32_t res, uint32_t target, uint32_t format, uint32_t bind,
                                uint32_t w, uint32_t h, uint32_t depth, uint32_t flags) {
    if (m_fail_create || res == 0 || res >= MAX_RES) return false;
    mres_t *r = &mres[res];
    memset(r, 0, sizeof *r);
    r->created = true; r->target = target; r->format = format; r->bind = bind;
    r->w = w; r->h = h; r->depth = depth; r->flags = flags;
    m_res_created++; m_create_calls++;
    return true;
}
bool virtgpu_resource_attach_backing(uint32_t res, uint64_t addr, uint32_t len) {
    if (m_fail_backing || res == 0 || res >= MAX_RES || !mres[res].created) return false;
    mres[res].addr = addr; mres[res].len = len; mres[res].attached = true;
    return true;
}
bool virtgpu_ctx_attach_resource(uint32_t res) {
    if (m_fail_ctx_attach || res == 0 || res >= MAX_RES || !mres[res].created) return false;
    mres[res].ctx = true; m_ctx_attach++;
    return true;
}
bool virtgpu_ctx_detach_resource(uint32_t res) {
    if (res == 0 || res >= MAX_RES) return false;
    if (mres[res].ctx) { mres[res].ctx = false; m_ctx_detach++; }
    return true;
}
bool virtgpu_resource_unref(uint32_t res) {
    if (res == 0 || res >= MAX_RES) return false;
    if (mres[res].created && !mres[res].unref) { mres[res].unref = true; m_res_unref++; }
    return true;
}
bool virtgpu_transfer_3d(uint32_t res, bool from_host, uint32_t w, uint32_t h, uint32_t d, uint32_t stride) {
    (void)d;
    if (res == 0 || res >= MAX_RES || !mres[res].created) return false;
    if (from_host) { if (m_fail_down) return false; }
    else if (m_fail_up) return false;
    mres[res].transfers++;
    m_transfer_calls++;
    if (from_host && m_host_render && mres[res].attached) {
        uint8_t *back = (uint8_t *)(uintptr_t)mres[res].addr;
        uint32_t seed;
        if (mres[res].bind & 1u) seed = 0xA5;        /* depth */
        else if (mres[res].bind & 2u) seed = 0x5A;   /* colour */
        else return true;
        if (!back || !stride) return true;
        for (uint32_t y = 0; y < h; y++) {
            if ((size_t)(y + 1u) * stride > mres[res].len) break;
            for (uint32_t x = 0; x < w; x++) {
                if ((size_t)x * 4u + 4u > stride) break;
                uint32_t v = 0x80000000u | ((y & 0xFFu) << 16) | ((x & 0xFFu) << 8) | seed;
                memcpy(back + (size_t)y * stride + (size_t)x * 4u, &v, 4);
            }
        }
    }
    return true;
}
bool virtgpu_submit_3d(const void *buf, uint32_t len) {
    if (m_fail_submit) return false;
    const uint32_t *w = (const uint32_t *)buf;
    uint32_t n = len / 4u;
    if (m_submit_calls == 0) {
        if (n > (uint32_t)ARRAY_LEN(m_cmd)) n = (uint32_t)ARRAY_LEN(m_cmd);
        if (w && n) memcpy(m_cmd, w, (size_t)n * 4u);
        m_cmd_words = n;
        parse_main_cmds();
    } else {
        if (n > (uint32_t)ARRAY_LEN(m_cleanup)) n = (uint32_t)ARRAY_LEN(m_cleanup);
        if (w && n) memcpy(m_cleanup, w, (size_t)n * 4u);
        m_cleanup_words = n;
        parse_cleanup_cmds();
    }
    m_submit_calls++;
    return true;
}

/* ---------------- SM3 token construction ---------------- */
typedef struct { uint32_t w[512]; int n; } code_t;
static void cw(code_t *c, uint32_t v) { if (c->n < (int)ARRAY_LEN(c->w)) c->w[c->n++] = v; }
static uint32_t reg_tok(int type, int idx) {
    return 0x80000000u | ((uint32_t)(type & 7) << 28) | ((uint32_t)(type & 24) << 8) | (uint32_t)idx;
}
static uint32_t dst_tok(int type, int idx, int mask, bool sat) {
    return reg_tok(type, idx) | ((uint32_t)mask << 16) | (sat ? 1u << 20 : 0);
}
static uint32_t src_tok(int type, int idx) { return reg_tok(type, idx) | 0x00E40000u; }
static uint32_t lane_tok(uint32_t t, int component) {
    unsigned swz = (t >> (16 + 2 * component)) & 3u;
    return (t & ~0x00FF0000u) | ((swz * 0x55u) << 16);
}
static void op_begin(code_t *c, uint32_t op, int nops) { cw(c, op | ((uint32_t)nops << 24)); }
static void dcl_in(code_t *c, int idx, int sem) {
    op_begin(c, 31, 2); cw(c, 0x80000005u | ((uint32_t)sem << 16)); cw(c, dst_tok(1, idx, 15, false));
}
static void dcl_samp(code_t *c, int idx) {
    op_begin(c, 31, 2); cw(c, 0x90000000u); cw(c, dst_tok(10, idx, 15, false));
}
static void dcl_out(code_t *c, int idx, int sem) {
    op_begin(c, 31, 2);
    cw(c, sem < 0 ? 0x80000000u : (0x80000005u | ((uint32_t)sem << 16)));
    cw(c, dst_tok(6, idx, 15, false));
}
static void def_const(code_t *c, int idx, float x, float y, float z, float w) {
    op_begin(c, 81, 5); cw(c, dst_tok(2, idx, 15, false));
    cw(c, fbits(x)); cw(c, fbits(y)); cw(c, fbits(z)); cw(c, fbits(w));
}
static void mov_op(code_t *c, uint32_t dst, uint32_t src) { op_begin(c, 1, 2); cw(c, dst); cw(c, src); }
static void ifc_op(code_t *c, int cmp, uint32_t a, uint32_t b) {
    op_begin(c, 41u | ((uint32_t)cmp << 16), 2); cw(c, a); cw(c, b);
}
static void else_op(code_t *c) { op_begin(c, 42, 0); }
static void endif_op(code_t *c) { op_begin(c, 43, 0); }
static void tex_op(code_t *c, bool explicit_lod, int sampler_slot) {
    op_begin(c, explicit_lod ? 95 : 66, 3);
    cw(c, dst_tok(0, 0, 15, false)); cw(c, src_tok(1, 0)); cw(c, src_tok(10, sampler_slot));
}

static void build_vs(code_t *c) {
    memset(c, 0, sizeof *c);
    cw(c, 0xFFFE0300u);
    dcl_in(c, 0, 0);
    dcl_out(c, 0, -1);
    dcl_out(c, 1, 1);
    mov_op(c, dst_tok(0, 0, 15, false), src_tok(1, 0));
    mov_op(c, dst_tok(6, 0, 15, false), src_tok(0, 0));
    mov_op(c, dst_tok(6, 1, 15, false), src_tok(0, 0));
    cw(c, 0xFFFFu);
}
static void build_vs_flow(code_t *c) {
    memset(c, 0, sizeof *c);
    cw(c, 0xFFFE0300u);
    dcl_in(c, 0, 0);
    dcl_out(c, 0, -1);
    def_const(c, 0, 0.5f, 0.0f, 0.0f, 0.0f);
    mov_op(c, dst_tok(0, 0, 15, false), src_tok(1, 0));
    ifc_op(c, 1, lane_tok(src_tok(1, 0), 0), lane_tok(src_tok(2, 0), 0));
    mov_op(c, dst_tok(6, 0, 15, false), src_tok(0, 0));
    else_op(c);
    mov_op(c, dst_tok(6, 0, 15, false), lane_tok(src_tok(2, 0), 1));
    endif_op(c);
    cw(c, 0xFFFFu);
}
static void build_ps_flow_only(code_t *c) {
    memset(c, 0, sizeof *c);
    cw(c, 0xFFFF0300u);
    dcl_in(c, 0, 1);
    def_const(c, 0, 0.5f, 0.25f, 0.75f, 1.0f);
    ifc_op(c, 1, lane_tok(src_tok(1, 0), 0), lane_tok(src_tok(2, 0), 0));
    mov_op(c, dst_tok(8, 0, 15, false), lane_tok(src_tok(2, 0), 0));
    else_op(c);
    mov_op(c, dst_tok(8, 0, 15, false), lane_tok(src_tok(2, 0), 1));
    endif_op(c);
    cw(c, 0xFFFFu);
}
static void build_ps_flow_tex(code_t *c) {
    memset(c, 0, sizeof *c);
    cw(c, 0xFFFF0300u);
    dcl_in(c, 0, 1);
    dcl_samp(c, 0);
    def_const(c, 0, 0.5f, 0.25f, 0.75f, 1.0f);
    tex_op(c, false, 0);
    ifc_op(c, 1, lane_tok(src_tok(1, 0), 0), lane_tok(src_tok(2, 0), 0));
    mov_op(c, dst_tok(8, 0, 15, false), src_tok(0, 0));
    else_op(c);
    mov_op(c, dst_tok(8, 0, 15, false), lane_tok(src_tok(2, 0), 1));
    endif_op(c);
    cw(c, 0xFFFFu);
}
static void build_ps_tex(code_t *c, bool explicit_lod) {
    memset(c, 0, sizeof *c);
    cw(c, 0xFFFF0300u);
    dcl_in(c, 0, 1);
    dcl_samp(c, 0);
    tex_op(c, explicit_lod, 0);
    mov_op(c, dst_tok(8, 0, 15, false), src_tok(0, 0));
    cw(c, 0xFFFFu);
}
static void build_ps_unclosed(code_t *c) {
    memset(c, 0, sizeof *c);
    cw(c, 0xFFFF0300u);
    dcl_in(c, 0, 1);
    def_const(c, 0, 0.5f, 0.0f, 0.0f, 0.0f);
    ifc_op(c, 1, lane_tok(src_tok(1, 0), 0), lane_tok(src_tok(2, 0), 0));
    mov_op(c, dst_tok(8, 0, 15, false), lane_tok(src_tok(2, 0), 0));
    cw(c, 0xFFFFu);
}
static void build_ps_bad_opcode(code_t *c) {
    memset(c, 0, sizeof *c);
    cw(c, 0xFFFF0300u);
    dcl_in(c, 0, 1);
    op_begin(c, 0x20, 0);
    cw(c, 0xFFFFu);
}
static void build_ps_bad_else(code_t *c) {
    memset(c, 0, sizeof *c);
    cw(c, 0xFFFF0300u);
    dcl_in(c, 0, 1);
    else_op(c);
    endif_op(c);
    cw(c, 0xFFFFu);
}
static void build_ps_deep_nest(code_t *c, int depth) {
    memset(c, 0, sizeof *c);
    cw(c, 0xFFFF0300u);
    dcl_in(c, 0, 1);
    def_const(c, 0, 0.5f, 0.0f, 0.0f, 0.0f);
    for (int i = 0; i < depth; i++)
        ifc_op(c, 1, lane_tok(src_tok(1, 0), 0), lane_tok(src_tok(2, 0), 0));
    mov_op(c, dst_tok(8, 0, 15, false), lane_tok(src_tok(2, 0), 0));
    for (int i = 0; i < depth; i++) endif_op(c);
    cw(c, 0xFFFFu);
}

/* ---------------- translation/sampler hook tests ---------------- */
static void translation_tests(void) {
    char text[16384];
    float constants[256][4];
    memset(constants, 0, sizeof constants);

    code_t vs, ps, sh;

    build_vs(&vs);
    check("minimal vertex shader translates", virgl_test_translate(vs.w, (uint32_t)vs.n, true, 4, 3, NULL, 0, text, sizeof text));
    check("vertex TGSI header/position", !strncmp(text, "VERT\n", 5) && strstr(text, "DCL OUT[0], POSITION") != NULL);
    check("vertex TGSI correction constants", strstr(text, "MAD OUT[0].x, TEMP[1].wwww, CONST[0].xxxx, TEMP[1].xxxx") != NULL &&
          strstr(text, "MAD OUT[0].z, TEMP[1].zzzz, CONST[0].wwww, -TEMP[1].wwww") != NULL);

    build_ps_flow_only(&ps);
    check("fragment flow shader translates", virgl_test_translate(ps.w, (uint32_t)ps.n, false, 4, 3, NULL, 0, text, sizeof text));
    check("TGSI FRAG header", !strncmp(text, "FRAG\n", 5));
    check("TGSI fragment declarations", strstr(text, "DCL IN[0], GENERIC[1], PERSPECTIVE\n") != NULL &&
          strstr(text, "DCL OUT[0], COLOR\n") != NULL && strstr(text, "DCL CONST[0]\n") != NULL &&
          strstr(text, "DCL TEMP[0]\n") != NULL);
    check("TGSI comparison mapping SGT + IF",
          strstr(text, "SGT TEMP[0].x, IN[0].xxxx, CONST[0].xxxx\n") != NULL &&
          strstr(text, "IF TEMP[0].xxxx\n") != NULL);
    check("TGSI structured ELSE/ENDIF",
          strstr(text, "ELSE\n") != NULL && strstr(text, "ENDIF\n") != NULL &&
          strstr(text, "MOV OUT[0], CONST[0].xxxx\n") != NULL &&
          strstr(text, "MOV OUT[0], CONST[0].yyyy\n") != NULL);
    check("branch temp declared within range", virgl_test_ntemps(ps.w, (uint32_t)ps.n, false, 4, 3, NULL, 0) == 0);

    /* All six SM3 comparison fields map to the matching TGSI set opcode. */
    const char *names[6] = { "SGT", "SEQ", "SGE", "SLT", "SNE", "SLE" };
    for (int cmp = 1; cmp <= 6; cmp++) {
        memset(&sh, 0, sizeof sh);
        cw(&sh, 0xFFFF0300u);
        dcl_in(&sh, 0, 1);
        def_const(&sh, 0, 0.5f, 0.0f, 0.0f, 0.0f);
        ifc_op(&sh, cmp, lane_tok(src_tok(1, 0), 0), lane_tok(src_tok(2, 0), 0));
        mov_op(&sh, dst_tok(8, 0, 15, false), lane_tok(src_tok(2, 0), 0));
        endif_op(&sh);
        cw(&sh, 0xFFFFu);
        bool ok = virgl_test_translate(sh.w, (uint32_t)sh.n, false, 4, 3, NULL, 0, text, sizeof text);
        char expect[64];
        snprintf(expect, sizeof expect, "%s TEMP[0].x, IN[0].xxxx, CONST[0].xxxx", names[cmp - 1]);
        check("IFC comparison opcode maps", ok && strstr(text, expect) != NULL);
    }

    /* Nested branches and temp allocation after existing temporaries. */
    memset(&sh, 0, sizeof sh);
    cw(&sh, 0xFFFF0300u);
    dcl_in(&sh, 0, 1);
    mov_op(&sh, dst_tok(0, 5, 15, false), src_tok(1, 0));
    def_const(&sh, 0, 0.5f, 0.0f, 0.0f, 0.0f);
    ifc_op(&sh, 1, lane_tok(src_tok(1, 0), 0), lane_tok(src_tok(2, 0), 0));
    ifc_op(&sh, 6, lane_tok(src_tok(0, 5), 0), lane_tok(src_tok(2, 0), 0));
    mov_op(&sh, dst_tok(8, 0, 15, false), src_tok(0, 5));
    else_op(&sh);
    mov_op(&sh, dst_tok(8, 0, 15, false), lane_tok(src_tok(2, 0), 0));
    endif_op(&sh);
    else_op(&sh);
    mov_op(&sh, dst_tok(8, 0, 15, false), lane_tok(src_tok(2, 0), 1));
    endif_op(&sh);
    cw(&sh, 0xFFFFu);
    check("nested flow translates", virgl_test_translate(sh.w, (uint32_t)sh.n, false, 4, 3, NULL, 0, text, sizeof text));
    check("nested branch temp follows TEMP[5]",
          strstr(text, "DCL TEMP[0..6]\n") != NULL &&
          strstr(text, "SGT TEMP[6].x, IN[0].xxxx, CONST[0].xxxx\n") != NULL &&
          strstr(text, "SLE TEMP[6].x, TEMP[5].xxxx, CONST[0].xxxx\n") != NULL);
    int nested_ifs = 0, nested_ends = 0;
    for (const char *p = text; (p = strstr(p, "  IF TEMP")) != NULL; p += 4) nested_ifs++;
    for (const char *p = text; (p = strstr(p, "  ENDIF")) != NULL; p += 4) nested_ends++;
    check("nested IF/ENDIF counts", nested_ifs == 2 && nested_ends == 2);

    /* Vertex-stage flow gets separate position and branch scratch temps. */
    build_vs_flow(&vs);
    check("vertex flow shader translates", virgl_test_translate(vs.w, (uint32_t)vs.n, true, 4, 3, NULL, 0, text, sizeof text));
    check("vertex scratch temp allocation", strstr(text, "DCL TEMP[0..2]\n") != NULL &&
          strstr(text, "SGT TEMP[2].x, IN[0].xxxx, CONST[0].xxxx\n") != NULL &&
          virgl_test_ntemps(vs.w, (uint32_t)vs.n, true, 4, 3, NULL, 0) == 2);

    /* Texture lookup forms. */
    build_ps_tex(&ps, false);
    check("TEX shader translates", virgl_test_translate(ps.w, (uint32_t)ps.n, false, 4, 3, NULL, 0, text, sizeof text));
    check("TEX TGSI operands", strstr(text, "TEX TEMP[0], IN[0].xyzw, SAMP[0], 2D\n") != NULL &&
          strstr(text, "DCL SAMP[0]\n") != NULL);
    build_ps_tex(&ps, true);
    check("TXL shader translates", virgl_test_translate(ps.w, (uint32_t)ps.n, false, 4, 3, NULL, 0, text, sizeof text));
    check("TXL TGSI operands", strstr(text, "TXL TEMP[0], IN[0].xyzw, SAMP[0], 2D\n") != NULL);

    /* Unsupported/malformed flow and opcodes must fail closed. */
    build_ps_unclosed(&ps);
    check("unclosed IFC rejected", !virgl_test_translate(ps.w, (uint32_t)ps.n, false, 4, 3, NULL, 0, text, sizeof text));
    build_ps_bad_opcode(&ps);
    check("unsupported SM3 opcode rejected", !virgl_test_translate(ps.w, (uint32_t)ps.n, false, 4, 3, NULL, 0, text, sizeof text));
    build_ps_bad_else(&ps);
    check("ELSE without IFC rejected", !virgl_test_translate(ps.w, (uint32_t)ps.n, false, 4, 3, NULL, 0, text, sizeof text));
    build_ps_deep_nest(&ps, 25);
    check("flow nesting depth limit", !virgl_test_translate(ps.w, (uint32_t)ps.n, false, 4, 3, NULL, 0, text, sizeof text));
    build_ps_deep_nest(&ps, 24);
    check("maximum flow nesting accepted", virgl_test_translate(ps.w, (uint32_t)ps.n, false, 4, 3, NULL, 0, text, sizeof text));

    /* Invalid comparison fields. */
    for (int bad_cmp = 0; bad_cmp <= 7; bad_cmp += 7) {
        memset(&sh, 0, sizeof sh);
        cw(&sh, 0xFFFF0300u);
        dcl_in(&sh, 0, 1);
        def_const(&sh, 0, 0.0f, 0.0f, 0.0f, 0.0f);
        op_begin(&sh, 41u | ((uint32_t)bad_cmp << 16), 2);
        cw(&sh, src_tok(1, 0)); cw(&sh, src_tok(2, 0));
        mov_op(&sh, dst_tok(8, 0, 15, false), lane_tok(src_tok(2, 0), 0));
        endif_op(&sh);
        cw(&sh, 0xFFFFu);
        check("invalid IFC comparison rejected",
              !virgl_test_translate(sh.w, (uint32_t)sh.n, false, 4, 3, NULL, 0, text, sizeof text));
    }

    /* DEF overlay and constants are preserved in the translation path. */
    build_vs(&vs);
    constants[1][0] = 3.0f;
    check("vertex translation with constants", virgl_test_translate(vs.w, (uint32_t)vs.n, true, 4, 3, (const float (*)[4])constants, 2, text, sizeof text));
}

static void sampler_tests(void) {
    check("wrap repeat maps to PIPE_TEX_WRAP_REPEAT", virgl_test_wrap(1) == 0);
    check("wrap mirror maps to PIPE_TEX_WRAP_MIRROR_REPEAT", virgl_test_wrap(2) == 4);
    check("wrap clamp maps to PIPE_TEX_WRAP_CLAMP_TO_EDGE", virgl_test_wrap(3) == 2);
    check("wrap border maps to PIPE_TEX_WRAP_CLAMP_TO_BORDER", virgl_test_wrap(4) == 3);
    check("wrap mode 0 rejected", virgl_test_wrap(0) < 0);
    check("wrap mode 5 rejected", virgl_test_wrap(5) < 0);

    uint32_t out[32];
    int nw = 0;
    uint32_t border = 0x80C04020u;
    bool ok = virgl_test_sampler(out, (int)ARRAY_LEN(out), &nw, 0x1234u, true, 1u, 4u, border);
    check("sampler state encodes", ok && nw == 10);
    check("sampler state command header", (out[0] & 0xFFu) == CCMD_CREATE_OBJECT &&
          ((out[0] >> 8) & 0xFFu) == OBJ_SAMPLER_STATE && (out[0] >> 16) == 9);
    check("sampler state handle", out[1] == 0x1234u);
    uint32_t s0 = out[2];
    check("sampler wrap_s repeat", (s0 & 7u) == 0u);
    check("sampler wrap_t border", ((s0 >> 3) & 7u) == 3u);
    check("sampler wrap_r follows s", ((s0 >> 6) & 7u) == 0u);
    check("sampler min filter linear", ((s0 >> 9) & 3u) == 1u);
    check("sampler mip filter none", ((s0 >> 11) & 3u) == 2u);
    check("sampler mag filter linear", ((s0 >> 13) & 3u) == 1u);
    check("sampler LOD fields", out[3] == 0u && out[4] == 0u && out[5] == fbits(1000.0f));
    check("sampler border RGBA floats",
          out[6] == fbits(0xC0u / 255.0f) && out[7] == fbits(0x40u / 255.0f) &&
          out[8] == fbits(0x20u / 255.0f) && out[9] == fbits(0x80u / 255.0f));

    ok = virgl_test_sampler(out, (int)ARRAY_LEN(out), &nw, 7u, false, 3u, 2u, 0xFFFFFFFFu);
    check("point/clamp/mirror sampler encodes", ok && nw == 10);
    s0 = out[2];
    check("point/clamp/mirror s0 fields",
          (s0 & 7u) == 2u && ((s0 >> 3) & 7u) == 4u && ((s0 >> 9) & 3u) == 0u &&
          ((s0 >> 11) & 3u) == 2u && ((s0 >> 13) & 3u) == 0u);
    check("white border floats", out[6] == fbits(1.0f) && out[7] == fbits(1.0f) &&
          out[8] == fbits(1.0f) && out[9] == fbits(1.0f));

    check("short sampler buffer rejected", !virgl_test_sampler(out, 4, &nw, 1u, true, 1u, 1u, 0));
}

/* ---------------- full draw encoder tests ---------------- */
enum { TW = 4, TH = 3 };
static uint8_t g_color[TW * TH * 4] __attribute__((aligned(16)));
static uint8_t g_color_orig[TW * TH * 4];
static float g_depth[TW * TH] __attribute__((aligned(16)));
static uint32_t g_depth_orig[TW * TH];
static float g_verts[3 * 4] = { -1.0f, -1.0f, 0.0f, 1.0f, 1.0f, -1.0f, 0.0f, 1.0f, 0.0f, 1.0f, 0.0f, 1.0f };
static uint16_t g_idx[3] = { 0, 1, 2 };
static uint8_t g_tex[2 * 2 * 4] = { 255, 0, 0, 255, 0, 255, 0, 255, 0, 0, 255, 255, 255, 255, 255, 255 };

static void init_draw(gpu3d_draw_t *d, const code_t *vs, const code_t *ps,
                      bool with_tex, bool with_depth) {
    memset(d, 0, sizeof *d);
    for (uint32_t y = 0; y < TH; y++) for (uint32_t x = 0; x < TW; x++) {
        uint32_t v = 0x22000000u | (y << 16) | (x << 8) | 0x44u;
        memcpy(g_color + ((size_t)y * TW + x) * 4u, &v, 4);
    }
    memcpy(g_color_orig, g_color, sizeof g_color);
    for (int i = 0; i < TW * TH; i++) g_depth_orig[i] = 0x3F800000u + (uint32_t)i;
    memcpy(g_depth, g_depth_orig, sizeof g_depth_orig);
    d->width = TW; d->height = TH; d->color_pitch = TW * 4; d->color = g_color; d->bgra = false;
    if (with_depth) { d->depth = g_depth; d->depth_pitch = TW * 4; }
    d->vertices = g_verts; d->nvertices = 3; d->input_slots = 1; d->input_mask = 1;
    d->indices = g_idx; d->nindices = 3; d->strip = false;
    d->vx = 0; d->vy = 0; d->vw = TW; d->vh = TH; d->minz = 0.0f; d->maxz = 1.0f;
    d->depth_test = with_depth; d->depth_write = with_depth; d->depth_func = 2;
    d->cull = 1; d->color_mask = 15; d->blend = false;
    d->src_blend = 2; d->dst_blend = 1; d->blend_op = 1;
    d->src_alpha = 2; d->dst_alpha = 1; d->alpha_op = 1;
    d->vs = (gpu3d_stage_t){ vs->w, (uint32_t)vs->n, 1, NULL, 0 };
    d->ps = (gpu3d_stage_t){ ps->w, (uint32_t)ps->n, 2, NULL, 0 };
    if (with_tex) {
        d->ntextures = 1;
        d->texture[0].data = g_tex; d->texture[0].width = 2; d->texture[0].height = 2;
        d->texture[0].pitch = 8; d->texture[0].bgra = false; d->texture[0].linear = true;
        d->texture[0].address_u = 1; d->texture[0].address_v = 4; d->texture[0].border = 0x80C04020u;
    }
}
static uint32_t color_word(uint32_t y, uint32_t x) {
    uint32_t v; memcpy(&v, g_color + ((size_t)y * TW + x) * 4u, 4); return v;
}
static uint32_t host_word(uint32_t row, uint32_t x, uint32_t seed) {
    return 0x80000000u | ((row & 0xFFu) << 16) | ((x & 0xFFu) << 8) | seed;
}
static bool color_untouched(void) { return memcmp(g_color, g_color_orig, sizeof g_color) == 0; }
static bool depth_untouched(void) {
    uint32_t now[TW * TH]; memcpy(now, g_depth, sizeof now);
    return memcmp(now, g_depth_orig, sizeof now) == 0;
}
static bool resources_released(void) {
    return m_res_created > 0 && m_res_created == m_res_unref && m_ctx_attach == m_ctx_detach;
}

static void encoder_tests(void) {
    code_t vs, ps;
    build_vs(&vs);
    build_ps_flow_tex(&ps);

    /* Initialisation failure must not leave the backend available. */
    mock_reset();
    m_ctx_ok = false;
    check("virgl init fails when host context fails", !gpu3d_virgl_backend.init());
    check("failed virgl init stays unavailable", !gpu3d_virgl_backend.available());
    m_ctx_ok = true;
    check("virgl init succeeds after context fixed", gpu3d_virgl_backend.init());
    check("virgl backend available after init", gpu3d_virgl_backend.available());
    m_avail = false;
    check("virgl availability follows host capability", !gpu3d_virgl_backend.available());
    m_avail = true;
    check("virgl available restored", gpu3d_virgl_backend.available());

    /* Full textured + flow-controlled draw: command encoding and readback. */
    mock_reset();
    gpu3d_draw_t d;
    init_draw(&d, &vs, &ps, true, false);
    uint32_t before = gpu3d_virgl_backend.completed_draws();
    bool ok = gpu3d_virgl_backend.draw(&d);
    check("virgl textured/flow draw succeeds", ok);
    check("virgl completed draw counter", gpu3d_virgl_backend.completed_draws() == before + 1);
    check("virgl draw submits main + cleanup", m_submit_calls == 2);
    check("virgl draw released resources", resources_released());
    check("virgl main has draw command", m_has_draw && m_draw_indices == 3 && m_draw_prim == 4);
    check("virgl cleanup destroys all created objects", m_create_cmds > 0 && m_destroy_cmds == m_create_cmds);
    check("virgl vertex TGSI uploaded", strstr(m_vs_tgsi, "VERT\n") != NULL &&
          strstr(m_vs_tgsi, "DCL OUT[1], GENERIC[1]\n") != NULL &&
          strstr(m_vs_tgsi, "MAD OUT[0].x, TEMP[1].wwww, CONST[0].xxxx, TEMP[1].xxxx\n") != NULL);
    check("virgl fragment TGSI uploaded", strstr(m_ps_tgsi, "FRAG\n") != NULL &&
          strstr(m_ps_tgsi, "TEX TEMP[0], IN[0].xyzw, SAMP[0], 2D\n") != NULL &&
          strstr(m_ps_tgsi, "SGT TEMP[1].x, IN[0].xxxx, CONST[0].xxxx\n") != NULL &&
          strstr(m_ps_tgsi, "IF TEMP[1].xxxx\n") != NULL &&
          strstr(m_ps_tgsi, "ELSE\n") != NULL && strstr(m_ps_tgsi, "ENDIF\n") != NULL);
    check("virgl sampler state in command stream", m_samp_count == 1 && m_samp_handle != 0);
    /* D3D's y-down viewport is reflected by the GL viewport/readback, so the
     * clockwise D3D front face (FrontCounterClockwise=0) is CCW in GL. */
    check("virgl rasterizer inverts D3D front-face winding",
          m_rast_count == 1 && ((m_rast_s0 >> 8) & 3u) == 0u && (m_rast_s0 & (1u << 15)) != 0);
    uint32_t expect_s0 = 0u | (3u << 3) | (0u << 6) | (1u << 9) | (2u << 11) | (1u << 13);
    check("virgl sampler wrap/filter bits", m_samp_s0 == expect_s0);
    check("virgl sampler border colour floats",
          m_samp_border[0] == fbits(0xC0u / 255.0f) && m_samp_border[1] == fbits(0x40u / 255.0f) &&
          m_samp_border[2] == fbits(0x20u / 255.0f) && m_samp_border[3] == fbits(0x80u / 255.0f));
    check("virgl colour upload transposes rows", m_color_upload_len == TW * TH * 4);
    if (m_color_upload_len == TW * TH * 4) {
        bool up_ok = true;
        for (uint32_t y = 0; y < TH; y++) for (uint32_t x = 0; x < TW; x++) {
            uint32_t got; memcpy(&got, m_color_upload + ((size_t)(TH - 1 - y) * TW + x) * 4u, 4);
            uint32_t want; memcpy(&want, g_color_orig + ((size_t)y * TW + x) * 4u, 4);
            if (got != want) up_ok = false;
        }
        check("virgl uploaded colour matches caller rows bottom-up", up_ok);
    }
    bool read_ok = true;
    for (uint32_t y = 0; y < TH; y++) for (uint32_t x = 0; x < TW; x++) {
        uint32_t want = host_word(TH - 1 - y, x, 0x5A);
        if (color_word(y, x) != want) read_ok = false;
    }
    check("virgl colour readback transposes rows back", read_ok);

    /* D3D front-counter-clockwise + back-face culling maps to the opposite GL
     * front-face rule while keeping the cull-face selection. */
    mock_reset();
    init_draw(&d, &vs, &ps, true, false);
    d.front_ccw = true; d.cull = 3;
    ok = gpu3d_virgl_backend.draw(&d);
    check("virgl rasterizer keeps CCW and culls back faces",
          ok && m_rast_count == 1 && ((m_rast_s0 >> 8) & 3u) == 2u && (m_rast_s0 & (1u << 15)) == 0);

    /* Strip topology + depth resources and depth readback. */
    mock_reset();
    init_draw(&d, &vs, &ps, true, true);
    d.strip = true;
    ok = gpu3d_virgl_backend.draw(&d);
    check("virgl depth strip draw succeeds", ok);
    check("virgl strip topology encoded", m_has_draw && m_draw_indices == 3 && m_draw_prim == 5);
    check("virgl depth draw released resources", resources_released());
    bool depth_ok = true;
    for (uint32_t y = 0; y < TH; y++) for (uint32_t x = 0; x < TW; x++) {
        uint32_t got; memcpy(&got, (const uint8_t *)g_depth + ((size_t)y * TW + x) * 4u, 4);
        if (got != host_word(TH - 1 - y, x, 0xA5)) depth_ok = false;
    }
    check("virgl depth readback transposes rows back", depth_ok);

    /* Explicit LOD fragment shader encoder path. */
    build_ps_tex(&ps, true);
    mock_reset();
    init_draw(&d, &vs, &ps, true, false);
    ok = gpu3d_virgl_backend.draw(&d);
    check("virgl TXL shader draw succeeds", ok && strstr(m_ps_tgsi, "TXL TEMP[0], IN[0].xyzw, SAMP[0], 2D\n") != NULL);
    check("virgl TXL draw released resources", resources_released());

    /* Flow-only fragment shader without textures. */
    build_ps_flow_only(&ps);
    mock_reset();
    init_draw(&d, &vs, &ps, false, false);
    ok = gpu3d_virgl_backend.draw(&d);
    check("virgl flow-only draw succeeds", ok && m_samp_count == 0 && m_has_draw);
    check("virgl flow-only draw released resources", resources_released());

    /* Fail-closed validation before submitting anything. */
    build_ps_flow_tex(&ps);
    mock_reset();
    init_draw(&d, &vs, &ps, true, false);
    d.texture[0].address_u = 5;
    check("unsupported address_u fails closed", !gpu3d_virgl_backend.draw(&d) &&
          color_untouched() && m_submit_calls == 0 && m_create_calls == 0);
    init_draw(&d, &vs, &ps, true, false);
    d.texture[0].address_v = 0;
    check("address mode 0 fails closed", !gpu3d_virgl_backend.draw(&d) &&
          color_untouched() && m_submit_calls == 0);
    init_draw(&d, &vs, &ps, true, false);
    d.texture[0].data = NULL;
    check("null texture data fails closed", !gpu3d_virgl_backend.draw(&d) &&
          color_untouched() && m_submit_calls == 0);
    init_draw(&d, &vs, &ps, true, false);
    d.texture[0].pitch = 4;
    check("short texture pitch fails closed", !gpu3d_virgl_backend.draw(&d) &&
          color_untouched() && m_submit_calls == 0);
    init_draw(&d, &vs, &ps, true, false);
    d.ntextures = 0;
    check("shader sampler beyond texture list fails closed", !gpu3d_virgl_backend.draw(&d) &&
          color_untouched() && m_submit_calls == 0);
    init_draw(&d, &vs, &ps, true, false);
    g_idx[2] = 3;
    check("out-of-range index fails closed", !gpu3d_virgl_backend.draw(&d) &&
          color_untouched() && m_submit_calls == 0);
    g_idx[2] = 2;
    init_draw(&d, &vs, &ps, true, false);
    d.input_mask = 2;
    check("input mask mismatch fails closed", !gpu3d_virgl_backend.draw(&d) &&
          color_untouched() && m_submit_calls == 0);

    /* Malformed flow or unsupported opcode fails closed. */
    code_t bad;
    build_ps_unclosed(&bad);
    mock_reset();
    init_draw(&d, &vs, &bad, true, false);
    check("unclosed flow shader fails closed", !gpu3d_virgl_backend.draw(&d) &&
          color_untouched() && m_submit_calls == 0 && m_create_calls == 0);
    build_ps_bad_opcode(&bad);
    init_draw(&d, &vs, &bad, true, false);
    check("unsupported opcode shader fails closed", !gpu3d_virgl_backend.draw(&d) &&
          color_untouched() && m_submit_calls == 0 && m_create_calls == 0);
    build_ps_bad_else(&bad);
    init_draw(&d, &vs, &bad, true, false);
    check("malformed ELSE shader fails closed", !gpu3d_virgl_backend.draw(&d) &&
          color_untouched() && m_submit_calls == 0 && m_create_calls == 0);
    build_ps_deep_nest(&bad, 25);
    init_draw(&d, &vs, &bad, true, false);
    check("over-deep flow nesting fails closed", !gpu3d_virgl_backend.draw(&d) &&
          color_untouched() && m_submit_calls == 0);

    /* Transport failures must not modify caller buffers. */
    build_ps_flow_tex(&ps);
    mock_reset();
    init_draw(&d, &vs, &ps, true, false);
    m_fail_create = true;
    check("resource creation failure fails closed", !gpu3d_virgl_backend.draw(&d) &&
          color_untouched() && m_submit_calls == 0);
    mock_reset();
    init_draw(&d, &vs, &ps, true, false);
    m_fail_backing = true;
    check("backing failure fails closed", !gpu3d_virgl_backend.draw(&d) &&
          color_untouched() && m_submit_calls == 0);
    mock_reset();
    init_draw(&d, &vs, &ps, true, false);
    m_fail_ctx_attach = true;
    check("context attach failure fails closed", !gpu3d_virgl_backend.draw(&d) &&
          color_untouched() && m_submit_calls == 0);
    mock_reset();
    init_draw(&d, &vs, &ps, true, false);
    m_fail_up = true;
    check("upload transfer failure fails closed", !gpu3d_virgl_backend.draw(&d) &&
          color_untouched() && m_submit_calls == 0);
    mock_reset();
    init_draw(&d, &vs, &ps, true, false);
    m_fail_submit = true;
    check("submission failure fails closed", !gpu3d_virgl_backend.draw(&d) &&
          color_untouched() && m_submit_calls == 0 && resources_released());
    mock_reset();
    init_draw(&d, &vs, &ps, true, true);
    m_fail_down = true;
    check("readback failure fails closed", !gpu3d_virgl_backend.draw(&d) &&
          color_untouched() && depth_untouched() && m_submit_calls == 2 && resources_released());
    /* Submit failure with depth leaves both caller buffers untouched. */
    mock_reset();
    init_draw(&d, &vs, &ps, true, true);
    m_host_render = false;
    m_fail_submit = true;
    check("submit failure leaves colour and depth untouched", !gpu3d_virgl_backend.draw(&d) &&
          color_untouched() && depth_untouched());
}

int main(void) {
    translation_tests();
    sampler_tests();
    encoder_tests();
    printf("virgl host tests: %s (%d checks)\n", failures ? "FAILED" : "passed", checks);
    return failures ? 1 : 0;
}
