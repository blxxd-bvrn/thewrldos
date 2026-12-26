/* d3d11.dll and dxgi.dll: native Direct3D 11 subset with optional GPU offload (SVGA3D/virgl).
 *
 * The Direct3D 11 subset has no fixed-function pipeline: every draw runs a vertex shader
 * and a pixel shader in compiled HLSL bytecode. The native engine accepts SM4,
 * an SM5.0 DXBC subset, and an SM6.0 DXIL subset (not D3D11/12 feature levels).
 * Eligible draws lower the shared IR to legacy SVGA3D shaders and commit only
 * fenced GPU readback. Other draws prepare both CPU interpreters once; scanline
 * spans step only live varying components, with depth/culling/blending.
 *
 * Implemented: D3D11CreateDevice(AndSwapChain), immediate device context, swap chains
 * that present into a window, buffers (vertex, index, constant; Map and
 * UpdateSubresource), 2D textures with shader resource, render target and depth
 * stencil views, input layouts, vertex and pixel shaders, sampler (point or
 * linear; wrap, mirror, clamp, border), rasterizer, depth-stencil and blend
 * states, Draw, DrawIndexed and DrawInstanced with triangle lists and strips.
 * Not implemented: geometry shaders, stencil, multisampling, line and point
 * primitives, stream output, mip levels below the first, HLSL compilation at
 * run time (D3D10CompileShader fails: programs must ship compiled shaders).
 *
 * The COM method tables are generated from mingw-w64's headers by
 * tools/gen_d3d11.py; methods that are not implemented return E_NOTIMPL. */
#include "w32.h"
#include "r3d.h"
#include "dxbc.h"
#include "shader_gpu.h"
#include "gpu3d.h"

bool w32_hwnd_client(uintptr_t hwnd, canvas_t **surf, rect_t *client);
void blit_scaled_alpha(canvas_t *dst, rect_t r, canvas_t *src, int alpha);

double floor(double); double ceil(double);
static inline float floorf_(float x) { return (float)floor(x); }
static inline float ceilf_(float x) { return (float)ceil(x); }

typedef int32_t HRESULT;
#define S_OK 0
#define S_FALSE 1
#define E_NOTIMPL ((HRESULT)0x80004001)
#define E_NOINTERFACE ((HRESULT)0x80004002)
#define E_FAIL ((HRESULT)0x80004005)
#define E_INVALIDARG ((HRESULT)0x80070057)
#define E_OUTOFMEMORY ((HRESULT)0x8007000E)
#define DXGI_ERROR_NOT_FOUND ((HRESULT)0x887A0002)
#define DXGI_ERROR_UNSUPPORTED ((HRESULT)0x887A0004)

/* ---------------- COM plumbing ---------------- */
enum { IF_SWAP, IF_FACTORY, IF_ADAPTER, IF_DXGIDEV, IF_DEVICE, IF_CONTEXT, IF_BUFFER, IF_TEX2D, IF_RTV, IF_DSV, IF_SRV,
       IF_VS, IF_PS, IF_GS, IF_LAYOUT, IF_SAMPLER, IF_RAST, IF_DEPTH, IF_BLEND, IF_COUNT };
typedef struct { int iface, index, nargs; const char *name; } method_t;
#define IDXGISwapChain IF_SWAP
#define IDXGIFactory IF_FACTORY
#define IDXGIAdapter IF_ADAPTER
#define IDXGIDevice IF_DXGIDEV
#define ID3D11Device IF_DEVICE
#define ID3D11DeviceContext IF_CONTEXT
#define ID3D11Buffer IF_BUFFER
#define ID3D11Texture2D IF_TEX2D
#define ID3D11RenderTargetView IF_RTV
#define ID3D11DepthStencilView IF_DSV
#define ID3D11ShaderResourceView IF_SRV
#define ID3D11VertexShader IF_VS
#define ID3D11PixelShader IF_PS
#define ID3D11GeometryShader IF_GS
#define ID3D11InputLayout IF_LAYOUT
#define ID3D11SamplerState IF_SAMPLER
#define ID3D11RasterizerState IF_RAST
#define ID3D11DepthStencilState IF_DEPTH
#define ID3D11BlendState IF_BLEND
static const method_t methods[] = {
#define M(i, idx, name, n) { i, idx, n, #name },
#include "d3d11_methods.h"
#undef M
};

typedef uintptr_t A;
#define STUB(n, ...) static HRESULT WINAPI stub##n(void *self, ##__VA_ARGS__) { (void)self; return E_NOTIMPL; }
STUB(0) STUB(1, A a) STUB(2, A a, A b) STUB(3, A a, A b, A c) STUB(4, A a, A b, A c, A d) STUB(5, A a, A b, A c, A d, A e)
STUB(6, A a, A b, A c, A d, A e, A f) STUB(7, A a, A b, A c, A d, A e, A f, A g) STUB(8, A a, A b, A c, A d, A e, A f, A g, A h)
STUB(9, A a, A b, A c, A d, A e, A f, A g, A h, A i) STUB(10, A a, A b, A c, A d, A e, A f, A g, A h, A i, A j)
static void *const stubs[] = { stub0, stub1, stub2, stub3, stub4, stub5, stub6, stub7, stub8, stub9, stub10 };

typedef struct { int iface; const char *name; void *fn; } impl_t;
static void *vtables[IF_COUNT][128];
static bool vt_ready;
static void build_vtables(void);
static const char *const iface_names[IF_COUNT] = { "IDXGISwapChain", "IDXGIFactory", "IDXGIAdapter", "IDXGIDevice", "ID3D11Device",
    "ID3D11DeviceContext", "ID3D11Buffer", "ID3D11Texture2D", "ID3D11RenderTargetView", "ID3D11DepthStencilView",
    "ID3D11ShaderResourceView", "ID3D11VertexShader", "ID3D11PixelShader", "ID3D11GeometryShader", "ID3D11InputLayout",
    "ID3D11SamplerState", "ID3D11RasterizerState", "ID3D11DepthStencilState", "ID3D11BlendState" };
WOW_VT_FOR(vt_for, vtables, 128, methods, ARRAY_LEN(methods), iface_names)       /* 32-bit programs: their own method tables */

typedef struct com { void **vt; int refs; int kind; struct device *dev; } com_t;
static void *com_new(int kind, size_t size, struct device *dev) {
    build_vtables();
    com_t *o = w32_alloc(w32_cur(), (uint32_t)size);
    if (!o) return NULL;
    memset(o, 0, size);
    o->vt = vt_for(kind); o->refs = 1; o->kind = kind; o->dev = dev;
    return o;
}
static void ref(void *o) { if (o) ((com_t *)o)->refs++; }
static uint32_t WINAPI Release(com_t *self);
static void unref(void *o) { if (o) Release(o); }
static void set_ref(void **slot, void *o) { ref(o); unref(*slot); *slot = o; }

/* ---------------- objects ---------------- */
typedef struct { uint32_t w, h, num, den, format, scanline, scaling; } mode_desc_t;
typedef struct {
    mode_desc_t buf; uint32_t ms_count, ms_quality, usage, count; uintptr_t hwnd; int32_t windowed; uint32_t effect, flags;
} swap_desc_t;
typedef struct { uint32_t bytes, usage, bind, cpu, misc, stride; } buffer_desc_t;
typedef struct { uint32_t w, h, mips, array, format, ms_count, ms_quality, usage, bind, cpu, misc; } tex2d_desc_t;
typedef struct { const void *mem; uint32_t pitch, slice; } subres_t;
typedef struct { const char *name; uint32_t index, format, slot, offset, cls, step; } elem_desc_t;
typedef struct { float x, y, w, h, minz, maxz; } viewport_t;
typedef struct { uint32_t fill, cull; int32_t front_ccw, bias; float bias_clamp, slope_bias; int32_t depth_clip, scissor, ms, aa; } rast_desc_t;
typedef struct { uint32_t fail, dfail, pass, func; } stencil_op_t;
typedef struct { int32_t enable; uint32_t write_mask, func; int32_t stencil; uint8_t rmask, wmask, pad[2]; stencil_op_t front, back; } depth_desc_t;
typedef struct { int32_t enable; uint32_t src, dst, op, src_a, dst_a, op_a; uint8_t mask; uint8_t pad[3]; } rt_blend_desc_t;
typedef struct { int32_t a2c, indep; rt_blend_desc_t rt[8]; } blend_desc_t;
typedef struct { uint32_t filter, au, av, aw; float bias; uint32_t aniso, cmp; float border[4], minlod, maxlod; } sampler_desc_t;
typedef struct { void *data; uint32_t pitch, depth_pitch; } mapped_t;

typedef struct { com_t c; buffer_desc_t d; uint8_t *data; } buffer_t;
typedef struct { com_t c; tex2d_desc_t d; uint32_t pitch, bpp; uint8_t *data, *scratch; bool gpu_depth24; } tex_t;
typedef struct { com_t c; tex_t *tex; } view_t;
typedef struct {
    com_t c; dxbc_shader_t *sh;
    shader_gpu_t *gpu;
    bool gpu_tried;
    uint64_t gpu_link;
} shader_t;
typedef struct { int reg, slot, format, sysval, mask; uint32_t offset, step; bool instance; } layout_elem_t;
typedef struct { com_t c; layout_elem_t e[DX_MAX_SIG]; int n; } layout_t;
typedef struct { com_t c; sampler_desc_t d; } sampler_t;
typedef struct { com_t c; rast_desc_t d; } rast_t;
typedef struct { com_t c; depth_desc_t d; } depthst_t;
typedef struct { com_t c; blend_desc_t d; } blendst_t;

typedef struct device {
    com_t c;
    struct { buffer_t *b; uint32_t stride, offset; } vb[8];
    buffer_t *ib; uint32_t ib_format, ib_offset;
    uint32_t topology;
    layout_t *layout;
    shader_t *vs, *ps;
    buffer_t *vs_cb[14], *ps_cb[14];
    view_t *srv[16];
    sampler_t *smp[16];
    view_t *rtv, *dsv;
    viewport_t vp; bool vp_set;
    rast_t *rs; depthst_t *ds; blendst_t *bs;
    float blend_factor[4]; uint32_t sample_mask, stencil_ref;
    uint32_t feature_level, creation_flags;
    struct context *immediate;
    bool force_cpu, last_gpu;
    uint32_t gpu_draws, cpu_draws;
} device_t;
typedef struct context { com_t c; } context_t;
typedef struct { com_t c; swap_desc_t d; tex_t *back; canvas_t *frame; } swap_t;
static device_t *d3d11_devices[64];
static bool d3d11_track(device_t *d, bool add) {
    for (int i = 0; i < 64; i++) {
        if (add) { if (!d3d11_devices[i]) { d3d11_devices[i] = d; return true; } }
        else if (d3d11_devices[i] == d) { d3d11_devices[i] = NULL; return true; }
    }
    return false;
}
static bool d3d11_is_device(void *p) { for (int i = 0; i < 64; i++) if (d3d11_devices[i] == p) return true; return false; }

/* ---------------- formats ---------------- */
enum { F_RGBA32F = 2, F_RGB32F = 6, F_RG32F = 16, F_RGBA8 = 28, F_RGBA8_SRGB = 29, F_RGBA8_UINT = 30, F_D32F = 40, F_R32F = 41,
       F_R32_UINT = 42, F_D24S8 = 45, F_RG8 = 49, F_R16_UINT = 57, F_R8 = 61, F_BGRA8 = 87, F_BGRX8 = 88, F_BGRA8_SRGB = 91 };
static int fmt_bytes(uint32_t f) {
    switch (f) {
    case F_RGBA32F: return 16; case F_RGB32F: return 12; case F_RG32F: return 8;
    case F_RGBA8: case F_RGBA8_SRGB: case F_RGBA8_UINT: case F_BGRA8: case F_BGRX8: case F_BGRA8_SRGB:
    case F_D32F: case F_R32F: case F_R32_UINT: case F_D24S8: return 4;
    case F_RG8: case F_R16_UINT: return 2;
    case F_R8: return 1;
    }
    return 0;
}
static void read_px(uint32_t f, const uint8_t *p, float *o) {
    const float *fp = (const float *)p;
    o[0] = o[1] = o[2] = 0; o[3] = 1;
    switch (f) {
    case F_RGBA32F: o[0] = fp[0]; o[1] = fp[1]; o[2] = fp[2]; o[3] = fp[3]; break;
    case F_RGB32F: o[0] = fp[0]; o[1] = fp[1]; o[2] = fp[2]; break;
    case F_RG32F: o[0] = fp[0]; o[1] = fp[1]; break;
    case F_R32F: case F_D32F: case F_D24S8: o[0] = fp[0]; break;
    case F_RGBA8: case F_RGBA8_SRGB: for (int i = 0; i < 4; i++) o[i] = p[i] / 255.0f; break;
    case F_BGRA8: case F_BGRA8_SRGB: o[0] = p[2] / 255.0f; o[1] = p[1] / 255.0f; o[2] = p[0] / 255.0f; o[3] = p[3] / 255.0f; break;
    case F_BGRX8: o[0] = p[2] / 255.0f; o[1] = p[1] / 255.0f; o[2] = p[0] / 255.0f; break;
    case F_RG8: o[0] = p[0] / 255.0f; o[1] = p[1] / 255.0f; break;
    case F_R8: o[0] = p[0] / 255.0f; break;
    case F_RGBA8_UINT: for (int i = 0; i < 4; i++) o[i] = (float)p[i]; break;
    case F_R32_UINT: { uint32_t v; memcpy(&v, p, 4); o[0] = (float)v; break; }
    }
}
/* vertex attributes keep integer formats as raw integers */
static void read_attr(uint32_t f, const uint8_t *p, vec4_t *o) {
    if (f == F_RGBA8_UINT) { for (int i = 0; i < 4; i++) o->u[i] = p[i]; return; }
    if (f == F_R32_UINT) { memcpy(&o->u[0], p, 4); o->u[1] = o->u[2] = 0; o->u[3] = 1; return; }
    vec4_t aligned = { 0 }; memcpy(&aligned, p, fmt_bytes(f));
    read_px(f, (const uint8_t *)&aligned, o->f);
}
static uint8_t to8(float v) { return !(v > 0) ? 0 : v >= 1 ? 255 : (uint8_t)(v * 255 + 0.5f); }
static uint32_t to_uint(float v) { return !(v > 0) ? 0 : v >= 4294967296.0f ? ~0u : (uint32_t)v; }
static void write_px(uint32_t f, uint8_t *p, const float *c) {
    float *fp = (float *)p;
    switch (f) {
    case F_RGBA32F: fp[0] = c[0]; fp[1] = c[1]; fp[2] = c[2]; fp[3] = c[3]; break;
    case F_RGB32F: fp[0] = c[0]; fp[1] = c[1]; fp[2] = c[2]; break;
    case F_RG32F: fp[0] = c[0]; fp[1] = c[1]; break;
    case F_R32F: fp[0] = c[0]; break;
    case F_RGBA8: case F_RGBA8_SRGB: for (int i = 0; i < 4; i++) p[i] = to8(c[i]); break;
    case F_BGRA8: case F_BGRA8_SRGB: case F_BGRX8: p[0] = to8(c[2]); p[1] = to8(c[1]); p[2] = to8(c[0]); p[3] = f == F_BGRX8 ? 255 : to8(c[3]); break;
    case F_RG8: p[0] = to8(c[0]); p[1] = to8(c[1]); break;
    case F_R8: p[0] = to8(c[0]); break;
    case F_RGBA8_UINT: for (int i = 0; i < 4; i++) p[i] = MIN(to_uint(c[i]), 255u); break;
    case F_R32_UINT: *(uint32_t *)p = to_uint(c[0]); break;
    }
}
static inline uint8_t *texel(tex_t *t, int x, int y) { return t->data + (size_t)y * t->pitch + (size_t)x * t->bpp; }

/* ---------------- IUnknown and device children ---------------- */
/* Interface identifiers, for QueryInterface. Only interfaces whose method tables
 * are really implemented are accepted; callers then take a supported fallback. */
static const uint8_t iid_unknown[16] = { 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xc0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46 };
static const uint8_t iid_swap[16] = { 0xa0, 0x36, 0x0d, 0x31, 0xe7, 0xd2, 0x0a, 0x4c, 0xaa, 0x04, 0x6a, 0x9d, 0x23, 0xb8, 0x88, 0x6a };
static const uint8_t iid_factory[16] = { 0xec, 0x66, 0x71, 0x7b, 0xc7, 0x21, 0xae, 0x44, 0xb2, 0x1a, 0xc9, 0xae, 0x32, 0x1a, 0xe3, 0x69 };
static const uint8_t iid_adapter[16] = { 0xe1, 0xe7, 0x11, 0x24, 0xac, 0x12, 0xcf, 0x4c, 0xbd, 0x14, 0x97, 0x98, 0xe8, 0x53, 0x4d, 0xc0 };
static const uint8_t iid_device[16] = { 0xdb, 0x6d, 0x6f, 0xdb, 0x77, 0xac, 0x88, 0x4e, 0x82, 0x53, 0x81, 0x9d, 0xf9, 0xbb, 0xf1, 0x40 };
static const uint8_t iid_context[16] = { 0x6c, 0xa9, 0xbf, 0xc0, 0x89, 0xe0, 0xfb, 0x44, 0x8e, 0xaf, 0x26, 0xf8, 0x79, 0x61, 0x90, 0xda };
static const uint8_t iid_buffer[16] = { 0x85, 0x0b, 0x57, 0x48, 0xee, 0xd1, 0xcd, 0x4f, 0xa2, 0x50, 0xeb, 0x35, 0x07, 0x22, 0xb0, 0x37 };
static const uint8_t iid_tex2d[16] = { 0xf2, 0xaa, 0x15, 0x6f, 0x08, 0xd2, 0x89, 0x4e, 0x9a, 0xb4, 0x48, 0x95, 0x35, 0xd3, 0x4f, 0x9c };
static const uint8_t iid_rtv[16] = { 0x67, 0xa0, 0xdb, 0xdf, 0x8d, 0x0b, 0x65, 0x48, 0x87, 0x5b, 0xd7, 0xb4, 0x51, 0x6c, 0xc1, 0x64 };
static const uint8_t iid_dsv[16] = { 0x2a, 0xc9, 0xda, 0x9f, 0x76, 0x18, 0xc3, 0x48, 0xaf, 0xad, 0x25, 0xb9, 0x4f, 0x84, 0xa9, 0xb6 };
static const uint8_t iid_srv[16] = { 0xe0, 0x6f, 0xe0, 0xb0, 0x92, 0x81, 0x1a, 0x4e, 0xb1, 0xca, 0x36, 0xd7, 0x41, 0x47, 0x10, 0xb2 };
static const uint8_t iid_vs[16] = { 0x64, 0x1d, 0x30, 0x3b, 0x78, 0xd6, 0x89, 0x42, 0x88, 0x97, 0x22, 0xf8, 0x92, 0x8b, 0x72, 0xf3 };
static const uint8_t iid_ps[16] = { 0x0d, 0xe4, 0x82, 0xea, 0xdc, 0x51, 0x33, 0x4f, 0x93, 0xd4, 0xdb, 0x7c, 0x91, 0x25, 0xae, 0x8c };
static const uint8_t iid_gs[16] = { 0x96, 0x5b, 0x32, 0x38, 0xfb, 0xef, 0x22, 0x40, 0xba, 0x02, 0x2e, 0x79, 0x5b, 0x70, 0x27, 0x5c };
static const uint8_t iid_layout[16] = { 0xdc, 0x9d, 0x81, 0xe4, 0xf0, 0x4c, 0x25, 0x40, 0xbd, 0x26, 0x5d, 0xe8, 0x2a, 0x3e, 0x07, 0xb7 };
static const uint8_t iid_sampler[16] = { 0x51, 0xea, 0x6f, 0xda, 0x4c, 0x56, 0x87, 0x44, 0x98, 0x10, 0xf0, 0xd0, 0xf9, 0xb4, 0xe3, 0xa5 };
static const uint8_t iid_rast[16] = { 0x81, 0xab, 0xb4, 0x9b, 0x1a, 0xab, 0x8f, 0x4d, 0xb5, 0x06, 0xfc, 0x04, 0x20, 0x0b, 0x6e, 0xe7 };
static const uint8_t iid_depth[16] = { 0xfb, 0x3e, 0x82, 0x03, 0x8f, 0x8d, 0x1c, 0x4e, 0x9a, 0xa2, 0xf6, 0x4b, 0xb2, 0xcb, 0xfd, 0xf1 };
static const uint8_t iid_blend[16] = { 0xaa, 0x8f, 0xb6, 0x75, 0x7d, 0x34, 0x59, 0x41, 0x8f, 0x45, 0xa0, 0x64, 0x0f, 0x01, 0xcd, 0x9a };
static const uint8_t iid_child[16] = { 0xc8, 0xe5, 0x41, 0x18, 0xb0, 0x16, 0x9b, 0x48, 0xbc, 0xc8, 0x44, 0xcf, 0xb0, 0xd5, 0xde, 0xae };
static const uint8_t iid_resource[16] = { 0xf3, 0x63, 0x8e, 0xdc, 0x2b, 0xd1, 0x52, 0x49, 0xb4, 0x7b, 0x5e, 0x45, 0x02, 0x6a, 0x86, 0x2d };
static const uint8_t iid_view[16] = { 0x16, 0x12, 0x9d, 0x83, 0x2e, 0xbb, 0x2b, 0x41, 0xb7, 0xf4, 0xa9, 0xdb, 0xeb, 0xe0, 0x8e, 0xd1 };
static bool iid_is(const void *iid, const uint8_t *g) { return iid && !memcmp(iid, g, 16); }
static HRESULT WINAPI QueryInterface(com_t *self, const void *iid, void **out) {
    if (!out) return E_INVALIDARG;
    *out = NULL;
    bool ok = iid_is(iid, iid_unknown);
    if (!ok) switch (self->kind) {
    case IF_SWAP: ok = iid_is(iid, iid_swap); break;
    case IF_FACTORY: ok = iid_is(iid, iid_factory); break;
    case IF_ADAPTER: ok = iid_is(iid, iid_adapter); break;
    case IF_DEVICE: ok = iid_is(iid, iid_device); break;
    case IF_CONTEXT: ok = iid_is(iid, iid_context) || iid_is(iid, iid_child); break;
    case IF_BUFFER: ok = iid_is(iid, iid_buffer) || iid_is(iid, iid_resource) || iid_is(iid, iid_child); break;
    case IF_TEX2D: ok = iid_is(iid, iid_tex2d) || iid_is(iid, iid_resource) || iid_is(iid, iid_child); break;
    case IF_RTV: ok = iid_is(iid, iid_rtv) || iid_is(iid, iid_view) || iid_is(iid, iid_child); break;
    case IF_DSV: ok = iid_is(iid, iid_dsv) || iid_is(iid, iid_view) || iid_is(iid, iid_child); break;
    case IF_SRV: ok = iid_is(iid, iid_srv) || iid_is(iid, iid_view) || iid_is(iid, iid_child); break;
    case IF_VS: ok = iid_is(iid, iid_vs) || iid_is(iid, iid_child); break;
    case IF_PS: ok = iid_is(iid, iid_ps) || iid_is(iid, iid_child); break;
    case IF_GS: ok = iid_is(iid, iid_gs) || iid_is(iid, iid_child); break;
    case IF_LAYOUT: ok = iid_is(iid, iid_layout) || iid_is(iid, iid_child); break;
    case IF_SAMPLER: ok = iid_is(iid, iid_sampler) || iid_is(iid, iid_child); break;
    case IF_RAST: ok = iid_is(iid, iid_rast) || iid_is(iid, iid_child); break;
    case IF_DEPTH: ok = iid_is(iid, iid_depth) || iid_is(iid, iid_child); break;
    case IF_BLEND: ok = iid_is(iid, iid_blend) || iid_is(iid, iid_child); break;
    }
    if (!ok) return E_NOINTERFACE;
    *out = self; self->refs++;
    return S_OK;
}
static uint32_t WINAPI AddRef(com_t *self) { return ++self->refs; }
static void device_unbind_all(device_t *d);
static uint32_t WINAPI Release(com_t *self) {
    if (--self->refs > 0) return self->refs;
    switch (self->kind) {
    case IF_BUFFER: kfree(((buffer_t *)self)->data); break;
    case IF_TEX2D: kfree(((tex_t *)self)->data); kfree(((tex_t *)self)->scratch); break;
    case IF_RTV: case IF_DSV: case IF_SRV: unref(((view_t *)self)->tex); break;
    case IF_VS: case IF_PS: case IF_GS: shader_gpu_free(((shader_t *)self)->gpu); dxbc_free(((shader_t *)self)->sh); break;
    case IF_SWAP: unref(((swap_t *)self)->back); if (((swap_t *)self)->frame) canvas_free(((swap_t *)self)->frame); break;
    case IF_CONTEXT: device_unbind_all(self->dev); break;
    case IF_DEVICE: {
        device_t *d = (device_t *)self;
        d3d11_track(d, false);
        if (d->immediate) { context_t *c = d->immediate; d->immediate = NULL; unref(&c->c); }
        device_unbind_all(d);
        break;
    }
    }
    self->vt = NULL;
    w32_free(w32_cur(), self);
    return 0;
}
static void WINAPI GetDevice(com_t *self, device_t **out) { if (out) { *out = self->dev; ref(self->dev); } }
static HRESULT WINAPI GetPrivateData(com_t *s, const void *g, uint32_t *size, void *data) { (void)s; (void)g; (void)data; if (size) *size = 0; return DXGI_ERROR_NOT_FOUND; }
static HRESULT WINAPI SetPrivateData(com_t *s, const void *g, uint32_t size, const void *data) { (void)s; (void)g; (void)size; (void)data; return S_OK; }
static HRESULT WINAPI SetPrivateDataInterface(com_t *s, const void *g, const void *u) { (void)s; (void)g; (void)u; return S_OK; }
static HRESULT WINAPI GetParent(com_t *s, const void *iid, void **out) { (void)s; (void)iid; if (out) *out = NULL; return E_NOINTERFACE; }

/* ---------------- resources ---------------- */
static void WINAPI GetType(com_t *s, uint32_t *t) { if (t) *t = s->kind == IF_BUFFER ? 1 : 3; }
static void WINAPI SetEvictionPriority(com_t *s, uint32_t p) { (void)s; (void)p; }
static uint32_t WINAPI GetEvictionPriority(com_t *s) { (void)s; return 0; }
static HRESULT WINAPI BufMap(buffer_t *b, uint32_t type, uint32_t flags, void **out) { (void)type; (void)flags; if (!out) return E_INVALIDARG; *out = b->data; return S_OK; }
static void WINAPI BufUnmap(buffer_t *b) { (void)b; }
static void WINAPI BufGetDesc(buffer_t *b, buffer_desc_t *d) { if (d) *d = b->d; }
typedef struct { void *data; uint32_t pitch; } mapped2d_t;
static HRESULT WINAPI TexMap(tex_t *t, uint32_t sub, uint32_t type, uint32_t flags, mapped2d_t *m) {
    (void)flags;
    if (!m) return E_INVALIDARG;
    uint32_t mip = sub % MAX(t->d.mips, 1);
    if (mip) {                                         /* smaller mips are accepted and not used */
        uint32_t w = MAX(1u, t->d.w >> mip), h = MAX(1u, t->d.h >> mip);
        kfree(t->scratch); t->scratch = kzalloc(w * h * t->bpp);
        m->data = t->scratch; m->pitch = w * t->bpp;
        return t->scratch ? S_OK : E_OUTOFMEMORY;
    }
    if(type!=1)t->gpu_depth24=false;          /* read-only mapping must retain depth precision */
    m->data = t->data; m->pitch = t->pitch;
    return S_OK;
}
static void WINAPI TexUnmap(tex_t *t, uint32_t sub) { (void)t; (void)sub; }
static void WINAPI TexGetDesc(tex_t *t, tex2d_desc_t *d) { if (d) *d = t->d; }
static void WINAPI ViewGetResource(view_t *v, tex_t **out) { if (out) { *out = v->tex; ref(v->tex); } }

static tex_t *tex_new(device_t *dev, const tex2d_desc_t *d) {
    int bpp = fmt_bytes(d->format);
    if (!bpp || !d->w || !d->h || d->w > 8192 || d->h > 8192) return NULL;
    tex_t *t = com_new(IF_TEX2D, sizeof(tex_t), dev);
    if (!t) return NULL;
    t->d = *d; if (!t->d.mips) t->d.mips = 1;
    t->bpp = bpp; t->pitch = d->w * bpp;
    t->data = kzalloc((size_t)t->pitch * d->h);
    if (!t->data) { Release(&t->c); return NULL; }
    return t;
}

/* ---------------- swap chain ---------------- */
static bool swap_buffers(swap_t *s) {
    canvas_t *surf; rect_t cr;
    uint32_t w = s->d.buf.w, h = s->d.buf.h;
    if ((!w || !h) && w32_hwnd_client(s->d.hwnd, &surf, &cr)) { w = cr.w; h = cr.h; }
    w = MAX(1u, w); h = MAX(1u, h);
    s->d.buf.w = w; s->d.buf.h = h;
    if (!s->d.buf.format) s->d.buf.format = F_RGBA8;
    tex2d_desc_t td = { w, h, 1, 1, s->d.buf.format, 1, 0, 0, 0x20 /* RENDER_TARGET */, 0, 0 };
    tex_t *t = tex_new(s->c.dev, &td);
    if (!t) return false;
    unref(s->back); s->back = t;
    return true;
}
static HRESULT WINAPI Present(swap_t *s, uint32_t sync, uint32_t flags) {
    (void)sync;
    if (flags & 1) return S_OK;                         /* DXGI_PRESENT_TEST */
    canvas_t *surf; rect_t cr;
    tex_t *t = s->back;
    if (!t || !w32_hwnd_client(s->d.hwnd, &surf, &cr)) return S_OK;
    if (!s->frame || s->frame->w != (int)t->d.w || s->frame->h != (int)t->d.h) {
        if (s->frame) canvas_free(s->frame);
        s->frame = canvas_new(t->d.w, t->d.h);
        if (!s->frame) return E_OUTOFMEMORY;
    }
    for (uint32_t y = 0; y < t->d.h; y++) {
        uint32_t *dst = s->frame->px + (size_t)y * s->frame->stride;
        const uint8_t *src = texel(t, 0, y);
        if (t->d.format == F_BGRA8 || t->d.format == F_BGRX8 || t->d.format == F_BGRA8_SRGB)
            for (uint32_t x = 0; x < t->d.w; x++) dst[x] = ((const uint32_t *)src)[x] | 0xFF000000u;
        else if (t->d.format == F_RGBA8 || t->d.format == F_RGBA8_SRGB)
            for (uint32_t x = 0; x < t->d.w; x++, src += 4) dst[x] = 0xFF000000u | (src[0] << 16) | (src[1] << 8) | src[2];
        else for (uint32_t x = 0; x < t->d.w; x++, src += t->bpp) { float c[4]; read_px(t->d.format, src, c); dst[x] = 0xFF000000u | (to8(c[0]) << 16) | (to8(c[1]) << 8) | to8(c[2]); }
    }
    if (cr.w == (int)t->d.w && cr.h == (int)t->d.h) blit(surf, cr.x, cr.y, s->frame, 0, 0, cr.w, cr.h);
    else { rect_t old = surf->clip; surf->clip = rect_intersect(cr, R(0, 0, surf->w, surf->h)); blit_scaled_alpha(surf, cr, s->frame, 255); surf->clip = old; }
    wm_need_redraw = true;
    task_yield();
    return S_OK;
}
static HRESULT WINAPI GetBuffer(swap_t *s, uint32_t i, const void *iid, void **out) {
    (void)iid;
    if (!out || i) return E_INVALIDARG;
    *out = s->back; ref(s->back);
    return s->back ? S_OK : E_FAIL;
}
static HRESULT WINAPI SetFullscreenState(swap_t *s, int32_t full, void *target) { (void)s; (void)target; return full ? DXGI_ERROR_UNSUPPORTED : S_OK; }
static HRESULT WINAPI GetFullscreenState(swap_t *s, int32_t *full, void **target) { (void)s; if (full) *full = 0; if (target) *target = NULL; return S_OK; }
static HRESULT WINAPI SwapGetDesc(swap_t *s, swap_desc_t *d) { if (!d) return E_INVALIDARG; *d = s->d; return S_OK; }
static HRESULT WINAPI ResizeBuffers(swap_t *s, uint32_t count, uint32_t w, uint32_t h, uint32_t fmt, uint32_t flags) {
    (void)count; (void)flags;
    s->d.buf.w = w; s->d.buf.h = h;
    if (fmt) s->d.buf.format = fmt;
    return swap_buffers(s) ? S_OK : E_OUTOFMEMORY;
}
static HRESULT WINAPI ResizeTarget(swap_t *s, const mode_desc_t *m) { (void)s; (void)m; return S_OK; }
static HRESULT WINAPI GetContainingOutput(swap_t *s, void **out) { (void)s; if (out) *out = NULL; return DXGI_ERROR_UNSUPPORTED; }
static HRESULT WINAPI GetLastPresentCount(swap_t *s, uint32_t *n) { (void)s; if (n) *n = 0; return S_OK; }

static HRESULT make_swapchain(device_t *dev, swap_desc_t *d, swap_t **out) {
    if (!d || !out) return E_INVALIDARG;
    swap_t *s = com_new(IF_SWAP, sizeof(swap_t), dev);
    if (!s) return E_OUTOFMEMORY;
    s->d = *d;
    if (!swap_buffers(s)) { Release(&s->c); return E_OUTOFMEMORY; }
    d->buf.w = s->d.buf.w; d->buf.h = s->d.buf.h;
    *out = s;
    return S_OK;
}
/* dxgi.dll's factory lives in d3d10.c; it forwards swaps for our devices here */
extern bool (*wrld_dxgi_swap_hook)(void *, void *, void **, int32_t *);
static bool d3d11_dxgi_swap_hook(void *dev, void *desc, void **out, int32_t *hr) {
    if (!d3d11_is_device(dev)) return false;
    swap_t *s = NULL;
    *hr = make_swapchain((device_t *)dev, (swap_desc_t *)desc, &s);
    if (*hr == S_OK) *out = s;
    return true;
}

/* ---------------- DXGI factory and adapter ---------------- */
static HRESULT WINAPI EnumAdapters(com_t *f, uint32_t i, com_t **out) {
    if (!out) return E_INVALIDARG;
    *out = NULL;
    if (i) return DXGI_ERROR_NOT_FOUND;
    *out = com_new(IF_ADAPTER, sizeof(com_t), f->dev);
    return *out ? S_OK : E_OUTOFMEMORY;
}
static HRESULT WINAPI MakeWindowAssociation(com_t *f, uintptr_t w, uint32_t fl) { (void)f; (void)w; (void)fl; return S_OK; }
static HRESULT WINAPI GetWindowAssociation(com_t *f, uintptr_t *w) { (void)f; if (w) *w = 0; return S_OK; }
static HRESULT WINAPI CreateSwapChain(com_t *f, device_t *dev, swap_desc_t *d, swap_t **out) { (void)f; return make_swapchain(dev, d, out); }
static HRESULT WINAPI EnumOutputs(com_t *a, uint32_t i, void **out) { (void)a; (void)i; if (out) *out = NULL; return DXGI_ERROR_NOT_FOUND; }
static HRESULT WINAPI AdapterGetDesc(com_t *a, uint16_t *d) {
    (void)a;
    if (!d) return E_INVALIDARG;
    memset(d, 0, 128 * 2 + 16 + 3 * sizeof(uintptr_t) + 8);
    const char *n = gpu3d_available() ? gpu3d_name() : "WRLD 3D (software rasterizer)";
    for (int i = 0; n[i]; i++) d[i] = n[i];
    uintptr_t *mem = (uintptr_t *)((uint8_t *)d + 128 * 2 + 16);
    mem[2] = 256u << 20;                               /* shared system memory */
    return S_OK;
}
static HRESULT WINAPI CheckInterfaceSupport(com_t *a, const void *iid, int64_t *ver) { (void)a; (void)iid; if (ver) *ver = 0; return S_OK; }

/* ---------------- device: resource creation ---------------- */
static HRESULT WINAPI CreateBuffer(device_t *d, const buffer_desc_t *bd, const subres_t *init, buffer_t **out) {
    if (!bd || !bd->bytes || bd->bytes > (256u << 20)) return E_INVALIDARG;
    if (!out) return S_FALSE;
    buffer_t *b = com_new(IF_BUFFER, sizeof(buffer_t), d);
    if (!b) return E_OUTOFMEMORY;
    b->d = *bd;
    b->data = kzalloc(bd->bytes + 16);
    if (!b->data) { Release(&b->c); return E_OUTOFMEMORY; }
    if (init && init->mem) memcpy(b->data, init->mem, bd->bytes);
    *out = b;
    return S_OK;
}
static HRESULT WINAPI CreateTexture2D(device_t *d, const tex2d_desc_t *td, const subres_t *init, tex_t **out) {
    if (!td) return E_INVALIDARG;
    if (!fmt_bytes(td->format)) { klog("w32: d3d11: texture format %u is not supported", td->format); return E_INVALIDARG; }
    if (!out) return S_FALSE;
    tex_t *t = tex_new(d, td);
    if (!t) return E_OUTOFMEMORY;
    if (init && init->mem)
        for (uint32_t y = 0; y < td->h; y++) memcpy(texel(t, 0, y), (const uint8_t *)init->mem + (size_t)y * (init->pitch ? init->pitch : t->pitch), t->pitch);
    *out = t;
    return S_OK;
}
static HRESULT make_view(device_t *d, int kind, tex_t *t, view_t **out) {
    if (!t || t->c.kind != IF_TEX2D) return E_INVALIDARG;
    if (!out) return S_FALSE;
    view_t *v = com_new(kind, sizeof(view_t), d);
    if (!v) return E_OUTOFMEMORY;
    v->tex = t; ref(t);
    *out = v;
    return S_OK;
}
static HRESULT WINAPI CreateShaderResourceView(device_t *d, tex_t *t, const void *desc, view_t **out) { (void)desc; return make_view(d, IF_SRV, t, out); }
static HRESULT WINAPI CreateRenderTargetView(device_t *d, tex_t *t, const void *desc, view_t **out) { (void)desc; return make_view(d, IF_RTV, t, out); }
static HRESULT WINAPI CreateDepthStencilView(device_t *d, tex_t *t, const void *desc, view_t **out) {
    (void)desc;
    if (t && t->bpp != 4) { klog("w32: d3d11: only 32-bit depth formats are supported"); return E_INVALIDARG; }
    return make_view(d, IF_DSV, t, out);
}
static HRESULT make_shader(device_t *d, int kind, const void *code, uintptr_t len, shader_t **out) {
    if (out) *out = NULL;
    char err[96];
    dxbc_shader_t *sh = dxbc_load(code, len, err, sizeof err);
    if (!sh) { klog("w32: d3d11: shader rejected: %s", err); return E_INVALIDARG; }
    if ((kind == IF_VS) != (dxbc_type(sh) == 1)) { dxbc_free(sh); klog("w32: d3d11: wrong shader type"); return E_INVALIDARG; }
    if (!out) { dxbc_free(sh); return S_FALSE; }
    shader_t *s = com_new(kind, sizeof(shader_t), d);
    if (!s) { dxbc_free(sh); return E_OUTOFMEMORY; }
    s->sh = sh;
    *out = s;
    return S_OK;
}
static HRESULT WINAPI CreateVertexShader(device_t *d, const void *code, uintptr_t len, void *class_linkage, shader_t **out) {
    (void)class_linkage; return make_shader(d, IF_VS, code, len, out);
}
static HRESULT WINAPI CreatePixelShader(device_t *d, const void *code, uintptr_t len, void *class_linkage, shader_t **out) {
    (void)class_linkage; return make_shader(d, IF_PS, code, len, out);
}
static HRESULT WINAPI CreateGeometryShader(device_t *d, const void *code, uintptr_t len, void *class_linkage, shader_t **out) {
    (void)d; (void)code; (void)len; (void)class_linkage; if (out) *out = NULL;
    klog("w32: d3d11: geometry shaders are not supported");
    return E_NOTIMPL;
}
static HRESULT WINAPI CreateInputLayout(device_t *d, const elem_desc_t *el, uint32_t n, const void *code, uintptr_t len, layout_t **out) {
    if (!el || n > DX_MAX_SIG) return E_INVALIDARG;
    char err[96];
    dxbc_shader_t *sh = dxbc_load(code, len, err, sizeof err);
    if (!sh) { klog("w32: d3d11: input layout: %s", err); return E_INVALIDARG; }
    const dxsig_t *sig; int ns = dxbc_inputs(sh, &sig);
    layout_t *l = com_new(IF_LAYOUT, sizeof(layout_t), d);
    if (!l) { dxbc_free(sh); return E_OUTOFMEMORY; }
    uint32_t next_off[16] = { 0 };
    for (uint32_t i = 0; i < n; i++) {
        layout_elem_t *e = &l->e[l->n++];
        if (!el[i].name || el[i].slot >= 8 || el[i].cls > 1) { Release(&l->c); dxbc_free(sh); return E_INVALIDARG; }
        e->slot = el[i].slot; e->format = el[i].format; e->instance = el[i].cls == 1; e->step = el[i].step;
        e->offset = el[i].offset == 0xFFFFFFFFu ? next_off[e->slot] : el[i].offset;
        next_off[e->slot] = e->offset + fmt_bytes(e->format);
        e->reg = -1;
        for (int k = 0; k < ns; k++) if (!strcasecmp(sig[k].name, el[i].name) && sig[k].index == (int)el[i].index) { e->reg = sig[k].reg; e->mask = sig[k].mask; }
        if (!fmt_bytes(e->format)) { klog("w32: d3d11: vertex format %u is not supported", e->format); e->reg = -1; }
    }
    /* system values the shader reads (SV_VertexID, SV_InstanceID) */
    for (int k = 0; k < ns && l->n < DX_MAX_SIG; k++)
        if (sig[k].sysval == 6 || sig[k].sysval == 8) { layout_elem_t *e = &l->e[l->n++]; e->reg = sig[k].reg; e->sysval = sig[k].sysval; e->mask = sig[k].mask; e->format = 0; }
    dxbc_free(sh);
    if (!out) { Release(&l->c); return S_FALSE; }
    *out = l;
    return S_OK;
}
#define STATE_CREATOR(fn, kind, type, desc_t) \
    static HRESULT WINAPI fn(device_t *d, const desc_t *desc, type **out) { \
        if (!desc) return E_INVALIDARG; if (!out) return S_FALSE; \
        type *s = com_new(kind, sizeof(type), d); if (!s) return E_OUTOFMEMORY; \
        s->d = *desc; *out = s; return S_OK; }
STATE_CREATOR(CreateBlendState, IF_BLEND, blendst_t, blend_desc_t)
STATE_CREATOR(CreateDepthStencilState, IF_DEPTH, depthst_t, depth_desc_t)
STATE_CREATOR(CreateRasterizerState, IF_RAST, rast_t, rast_desc_t)
STATE_CREATOR(CreateSamplerState, IF_SAMPLER, sampler_t, sampler_desc_t)
static void WINAPI StateGetDesc(com_t *s, void *d) {
    if (!d) return;
    switch (s->kind) {
    case IF_BLEND: memcpy(d, &((blendst_t *)s)->d, sizeof(blend_desc_t)); break;
    case IF_DEPTH: memcpy(d, &((depthst_t *)s)->d, sizeof(depth_desc_t)); break;
    case IF_RAST: memcpy(d, &((rast_t *)s)->d, sizeof(rast_desc_t)); break;
    case IF_SAMPLER: memcpy(d, &((sampler_t *)s)->d, sizeof(sampler_desc_t)); break;
    }
}
static HRESULT WINAPI CheckFormatSupport(device_t *d, uint32_t f, uint32_t *s) {
    (void)d; if (!s) return E_INVALIDARG;
    uint32_t sup = 0;
    if (fmt_bytes(f)) {
        sup = 0x1 | 0x2 | 0x4 | 0x20 | 0x100 | 0x200 | 0x1000 | 0x2000 | 0x4000 | 0x8000 | 0x20000 | 0x80000 | 0x200000;
        if (f == F_D32F || f == F_D24S8) sup = (sup & ~0x8000u) | 0x10000;
        if (f == F_RGBA8_UINT || f == F_R32_UINT || f == F_R32F) sup &= ~0x8000u;
    }
    *s = sup;
    return *s ? S_OK : E_FAIL;
}
static HRESULT WINAPI CheckFeatureSupport(device_t *d, uint32_t feature, void *data, uint32_t size) {
    (void)d;
    if (!data) return E_INVALIDARG;
    memset(data, 0, size);
    if (feature == 0 /* D3D11_FEATURE_THREADING */ && size >= 8) { ((uint8_t *)data)[0] = 1; ((uint8_t *)data)[1] = 1; }
    return S_OK;
}
static uint32_t WINAPI GetFeatureLevel(device_t *d) { return d ? d->feature_level : 0xb000; }
static uint32_t WINAPI GetCreationFlags(device_t *d) { return d ? d->creation_flags : 0; }
static HRESULT WINAPI GetImmediateContext(device_t *d, context_t **out) {
    if (!out) return E_INVALIDARG;
    *out = d ? d->immediate : NULL;
    if (*out) ref(&(*out)->c);
    return d && d->immediate ? S_OK : E_FAIL;
}
static HRESULT WINAPI CheckMultisampleQualityLevels(device_t *d, uint32_t f, uint32_t n, uint32_t *q) { (void)d; (void)f; if (q) *q = n == 1; return S_OK; }
static HRESULT WINAPI GetDeviceRemovedReason(device_t *d) { (void)d; return S_OK; }
static HRESULT WINAPI SetExceptionMode(device_t *d, uint32_t m) { (void)d; (void)m; return S_OK; }
static uint32_t WINAPI GetExceptionMode(device_t *d) { (void)d; return 0; }

/* ---------------- device: pipeline state (immediate context) ---------------- */
static void set_list(void **slots, int max, uint32_t start, uint32_t n, void *const *objs) {
    for (uint32_t i = 0; i < n && start + i < (uint32_t)max; i++) set_ref(&slots[start + i], objs ? objs[i] : NULL);
}
static void WINAPI VSSetConstantBuffers(context_t *ctx, uint32_t s, uint32_t n, buffer_t *const *b) { device_t *d = ctx->c.dev; set_list((void **)d->vs_cb, 14, s, n, (void *const *)b); }
static void WINAPI PSSetConstantBuffers(context_t *ctx, uint32_t s, uint32_t n, buffer_t *const *b) { device_t *d = ctx->c.dev; set_list((void **)d->ps_cb, 14, s, n, (void *const *)b); }
static void WINAPI GSSetConstantBuffers(context_t *ctx, uint32_t s, uint32_t n, buffer_t *const *b) { (void)ctx; (void)s; (void)n; (void)b; }
static void WINAPI PSSetShaderResources(context_t *ctx, uint32_t s, uint32_t n, view_t *const *v) { device_t *d = ctx->c.dev; set_list((void **)d->srv, 16, s, n, (void *const *)v); }
static void WINAPI VSSetShaderResources(context_t *ctx, uint32_t s, uint32_t n, view_t *const *v) { (void)ctx; (void)s; (void)n; (void)v; }
static void WINAPI GSSetShaderResources(context_t *ctx, uint32_t s, uint32_t n, view_t *const *v) { (void)ctx; (void)s; (void)n; (void)v; }
static void WINAPI PSSetSamplers(context_t *ctx, uint32_t s, uint32_t n, sampler_t *const *v) { device_t *d = ctx->c.dev; set_list((void **)d->smp, 16, s, n, (void *const *)v); }
static void WINAPI VSSetSamplers(context_t *ctx, uint32_t s, uint32_t n, sampler_t *const *v) { (void)ctx; (void)s; (void)n; (void)v; }
static void WINAPI GSSetSamplers(context_t *ctx, uint32_t s, uint32_t n, sampler_t *const *v) { (void)ctx; (void)s; (void)n; (void)v; }
static void WINAPI VSSetShader(context_t *ctx, shader_t *s, void *const *ci, uint32_t n) { (void)ci; (void)n; device_t *d = ctx->c.dev; set_ref((void **)&d->vs, s); }
static void WINAPI PSSetShader(context_t *ctx, shader_t *s, void *const *ci, uint32_t n) { (void)ci; (void)n; device_t *d = ctx->c.dev; set_ref((void **)&d->ps, s); }
static void WINAPI GSSetShader(context_t *ctx, shader_t *s, void *const *ci, uint32_t n) { (void)ctx; (void)s; (void)ci; (void)n; }
static void WINAPI IASetInputLayout(context_t *ctx, layout_t *l) { device_t *d = ctx->c.dev; set_ref((void **)&d->layout, l); }
static void WINAPI IASetVertexBuffers(context_t *ctx, uint32_t s, uint32_t n, buffer_t *const *b, const uint32_t *stride, const uint32_t *off) {
    device_t *d = ctx->c.dev;
    for (uint32_t i = 0; i < n && s + i < 8; i++) {
        set_ref((void **)&d->vb[s + i].b, b ? b[i] : NULL);
        d->vb[s + i].stride = stride ? stride[i] : 0; d->vb[s + i].offset = off ? off[i] : 0;
    }
}
static void WINAPI IASetIndexBuffer(context_t *ctx, buffer_t *b, uint32_t fmt, uint32_t off) { device_t *d = ctx->c.dev; set_ref((void **)&d->ib, b); d->ib_format = fmt; d->ib_offset = off; }
static void WINAPI IASetPrimitiveTopology(context_t *ctx, uint32_t t) { device_t *d = ctx->c.dev; d->topology = t; }
static void WINAPI IAGetPrimitiveTopology(context_t *ctx, uint32_t *t) { device_t *d = ctx->c.dev; if (t) *t = d->topology; }
static void WINAPI OMSetRenderTargets(context_t *ctx, uint32_t n, view_t *const *rt, view_t *ds) {
    device_t *d = ctx->c.dev;
    set_ref((void **)&d->rtv, n && rt ? rt[0] : NULL);
    set_ref((void **)&d->dsv, ds);
}
static void WINAPI OMGetRenderTargets(context_t *ctx, uint32_t n, view_t **rt, view_t **ds) {
    device_t *d = ctx->c.dev;
    for (uint32_t i = 0; rt && i < n; i++) { rt[i] = i ? NULL : d->rtv; ref(rt[i]); }
    if (ds) { *ds = d->dsv; ref(d->dsv); }
}
static void WINAPI OMSetBlendState(context_t *ctx, blendst_t *b, const float *factor, uint32_t mask) {
    device_t *d = ctx->c.dev;
    if (factor) for (int i = 0; i < 4; i++) d->blend_factor[i] = factor[i];
    d->sample_mask = mask;
    set_ref((void **)&d->bs, b);
}
static void WINAPI OMGetBlendState(context_t *ctx, blendst_t **out, float *factor, uint32_t *mask) {
    device_t *d = ctx->c.dev;
    if (out) { *out = d->bs; ref(*out); }
    if (factor) for (int i = 0; i < 4; i++) factor[i] = d->blend_factor[i];
    if (mask) *mask = d->sample_mask;
}
static void WINAPI OMSetDepthStencilState(context_t *ctx, depthst_t *s, uint32_t ref_) { device_t *d = ctx->c.dev; d->stencil_ref = ref_; set_ref((void **)&d->ds, s); }
static void WINAPI OMGetDepthStencilState(context_t *ctx, depthst_t **out, uint32_t *ref_) {
    device_t *d = ctx->c.dev;
    if (out) { *out = d->ds; ref(*out); }
    if (ref_) *ref_ = d->stencil_ref;
}
static void WINAPI RSSetState(context_t *ctx, rast_t *s) { device_t *d = ctx->c.dev; set_ref((void **)&d->rs, s); }
static void WINAPI RSGetState(context_t *ctx, rast_t **out) { device_t *d = ctx->c.dev; if (out) { *out = d->rs; ref(*out); } }
static void WINAPI RSSetViewports(context_t *ctx, uint32_t n, const viewport_t *v) { device_t *d = ctx->c.dev; if (n && v) { d->vp = v[0]; d->vp_set = true; } }
static void WINAPI RSGetViewports(context_t *ctx, uint32_t *n, viewport_t *v) { device_t *d = ctx->c.dev; if (n) { if (v && *n) v[0] = d->vp; *n = d->vp_set; } }
static void WINAPI RSSetScissorRects(context_t *ctx, uint32_t n, const void *r) { (void)ctx; (void)n; (void)r; }
static void WINAPI RSGetScissorRects(context_t *ctx, uint32_t *n, void *r) { (void)ctx; (void)r; if (n) *n = 0; }
static void WINAPI ClearRenderTargetView(context_t *ctx, view_t *v, const float *c) {
    (void)ctx;
    if (!v || !c || !v->tex) return;
    tex_t *t = v->tex;
    uint8_t px[16]; write_px(t->d.format, px, c);
    if (t->bpp == 4) {
        uint32_t vv; memcpy(&vv, px, 4);
        for (uint32_t y = 0; y < t->d.h; y++) { uint32_t *row = (uint32_t *)texel(t, 0, y); for (uint32_t x = 0; x < t->d.w; x++) row[x] = vv; }
    } else for (uint32_t y = 0; y < t->d.h; y++) for (uint32_t x = 0; x < t->d.w; x++) memcpy(texel(t, x, y), px, t->bpp);
}
static void WINAPI ClearDepthStencilView(context_t *ctx, view_t *v, uint32_t flags, float depth, uint8_t stencil) {
    (void)ctx; (void)stencil;
    if (!v || !v->tex || !(flags & 1)) return;
    tex_t *t = v->tex;
    t->gpu_depth24=false;
    for (uint32_t y = 0; y < t->d.h; y++) { float *row = (float *)texel(t, 0, y); for (uint32_t x = 0; x < t->d.w; x++) row[x] = depth; }
}
static void WINAPI GenerateMips(context_t *ctx, view_t *v) { (void)ctx; (void)v; }
static void WINAPI Flush(context_t *ctx) { (void)ctx; }
static void WINAPI UpdateSubresource(context_t *ctx, com_t *res, uint32_t sub, const uint32_t *box, const void *src, uint32_t pitch, uint32_t depth_pitch) {
    (void)ctx; (void)depth_pitch;
    if (!res || !src) return;
    if (res->kind == IF_BUFFER) {
        buffer_t *b = (buffer_t *)res;
        uint32_t x0 = box ? box[0] : 0, x1 = box ? box[3] : b->d.bytes;
        if (x0 < x1 && x1 <= b->d.bytes) memcpy(b->data + x0, src, x1 - x0);
    } else if (res->kind == IF_TEX2D && sub == 0) {
        tex_t *t = (tex_t *)res;
        t->gpu_depth24=false;
        uint32_t x0 = box ? box[0] : 0, y0 = box ? box[1] : 0, x1 = box ? box[3] : t->d.w, y1 = box ? box[4] : t->d.h;
        if (x1 > t->d.w || y1 > t->d.h || x0 >= x1 || y0 >= y1) return;
        for (uint32_t y = y0; y < y1; y++) memcpy(texel(t, x0, y), (const uint8_t *)src + (size_t)(y - y0) * pitch, (x1 - x0) * t->bpp);
    }
}
static void WINAPI CopyResource(context_t *ctx, com_t *dst, com_t *src) {
    (void)ctx;
    if (!dst || !src || dst->kind != src->kind) return;
    if (dst->kind == IF_BUFFER) { buffer_t *a = (buffer_t *)dst, *b = (buffer_t *)src; memcpy(a->data, b->data, MIN(a->d.bytes, b->d.bytes)); }
    else if (dst->kind == IF_TEX2D) {
        tex_t *a = (tex_t *)dst, *b = (tex_t *)src;
        a->gpu_depth24=b->gpu_depth24&&a->d.format==b->d.format;
        if (a->bpp == b->bpp) for (uint32_t y = 0; y < MIN(a->d.h, b->d.h); y++) memcpy(texel(a, 0, y), texel(b, 0, y), MIN(a->pitch, b->pitch));
    }
}
static void WINAPI CopySubresourceRegion(context_t *ctx, com_t *dst, uint32_t dst_sub, uint32_t dst_x, uint32_t dst_y, uint32_t dst_z,
                                         com_t *src, uint32_t src_sub, const uint32_t *box) {
    (void)ctx; (void)dst_sub; (void)dst_z; (void)src_sub;
    if (!dst || !src || dst->kind != src->kind) return;
    if (dst->kind == IF_TEX2D) {
        tex_t *a = (tex_t *)dst, *b = (tex_t *)src;
        if (a->bpp != b->bpp) return;
        uint32_t sx = box ? box[0] : 0, sy = box ? box[1] : 0, ex = box ? box[3] : b->d.w, ey = box ? box[4] : b->d.h;
        ex = MIN(ex, b->d.w); ey = MIN(ey, b->d.h);
        if (sx >= ex || sy >= ey || dst_x + (ex - sx) > a->d.w || dst_y + (ey - sy) > a->d.h) return;
        for (uint32_t y = sy; y < ey; y++) memcpy(texel(a, dst_x, dst_y + (y - sy)), texel(b, sx, y), (ex - sx) * a->bpp);
    } else if (dst->kind == IF_BUFFER) {
        buffer_t *a = (buffer_t *)dst, *b = (buffer_t *)src;
        uint32_t sx = box ? box[0] : 0, ex = box ? box[3] : b->d.bytes;
        ex = MIN(ex, b->d.bytes);
        if (sx < ex && dst_x < a->d.bytes) memcpy(a->data + dst_x, b->data + sx, MIN(ex - sx, a->d.bytes - dst_x));
    }
}
static HRESULT WINAPI CtxMap(context_t *ctx, com_t *res, uint32_t sub, uint32_t map_type, uint32_t flags, mapped_t *m) {
    (void)ctx; (void)map_type; (void)flags;
    if (!m) return E_INVALIDARG;
    memset(m, 0, sizeof *m);
    if (!res) return E_INVALIDARG;
    if (res->kind == IF_BUFFER) { buffer_t *b = (buffer_t *)res; m->data = b->data; return S_OK; }
    if (res->kind == IF_TEX2D) {
        tex_t *t = (tex_t *)res;
        uint32_t mip = sub % MAX(t->d.mips, 1);
        if (mip) {
            uint32_t w = MAX(1u, t->d.w >> mip), h = MAX(1u, t->d.h >> mip);
            kfree(t->scratch); t->scratch = kzalloc(w * h * t->bpp);
            if (!t->scratch) return E_OUTOFMEMORY;
            m->data = t->scratch; m->pitch = w * t->bpp; m->depth_pitch = m->pitch * h;
            return S_OK;
        }
        t->gpu_depth24 = false;
        m->data = t->data; m->pitch = t->pitch; m->depth_pitch = t->pitch * t->d.h;
        return S_OK;
    }
    return E_INVALIDARG;
}
static void WINAPI CtxUnmap(context_t *ctx, com_t *res, uint32_t sub) { (void)ctx; (void)res; (void)sub; }
static void device_unbind_all(device_t *d) {
    for (int i = 0; i < 8; i++) set_ref((void **)&d->vb[i].b, NULL);
    for (int i = 0; i < 14; i++) { set_ref((void **)&d->vs_cb[i], NULL); set_ref((void **)&d->ps_cb[i], NULL); }
    for (int i = 0; i < 16; i++) { set_ref((void **)&d->srv[i], NULL); set_ref((void **)&d->smp[i], NULL); }
    set_ref((void **)&d->ib, NULL); set_ref((void **)&d->layout, NULL);
    set_ref((void **)&d->vs, NULL); set_ref((void **)&d->ps, NULL);
    set_ref((void **)&d->rtv, NULL); set_ref((void **)&d->dsv, NULL);
    set_ref((void **)&d->rs, NULL); set_ref((void **)&d->ds, NULL); set_ref((void **)&d->bs, NULL);
}
static void WINAPI ClearState(context_t *ctx) {
    device_t *d = ctx->c.dev;
    device_unbind_all(d); d->topology = 0; d->vp_set = false; d->sample_mask = 0xFFFFFFFFu;
}
static void WINAPI VSGetConstantBuffers(context_t *ctx, uint32_t s, uint32_t n, buffer_t **out) {
    device_t *d = ctx->c.dev;
    for (uint32_t i = 0; out && i < n; i++) { out[i] = s + i < 14 ? d->vs_cb[s + i] : NULL; ref(out[i]); }
}
static void WINAPI PSGetConstantBuffers(context_t *ctx, uint32_t s, uint32_t n, buffer_t **out) {
    device_t *d = ctx->c.dev;
    for (uint32_t i = 0; out && i < n; i++) { out[i] = s + i < 14 ? d->ps_cb[s + i] : NULL; ref(out[i]); }
}
static void WINAPI PSGetShaderResources(context_t *ctx, uint32_t s, uint32_t n, view_t **out) {
    device_t *d = ctx->c.dev;
    for (uint32_t i = 0; out && i < n; i++) { out[i] = s + i < 16 ? d->srv[s + i] : NULL; ref(out[i]); }
}
static void WINAPI PSGetSamplers(context_t *ctx, uint32_t s, uint32_t n, sampler_t **out) {
    device_t *d = ctx->c.dev;
    for (uint32_t i = 0; out && i < n; i++) { out[i] = s + i < 16 ? d->smp[s + i] : NULL; ref(out[i]); }
}
static void WINAPI PSGetShader(context_t *ctx, shader_t **out, void **ci, uint32_t *n) { device_t *d = ctx->c.dev; if (out) { *out = d->ps; ref(*out); } if (ci) *ci = NULL; if (n) *n = 0; }
static void WINAPI VSGetShader(context_t *ctx, shader_t **out, void **ci, uint32_t *n) { device_t *d = ctx->c.dev; if (out) { *out = d->vs; ref(*out); } if (ci) *ci = NULL; if (n) *n = 0; }
static void WINAPI IAGetInputLayout(context_t *ctx, layout_t **out) { device_t *d = ctx->c.dev; if (out) { *out = d->layout; ref(*out); } }
static void WINAPI IAGetVertexBuffers(context_t *ctx, uint32_t s, uint32_t n, buffer_t **out, uint32_t *strides, uint32_t *offsets) {
    device_t *d = ctx->c.dev;
    for (uint32_t i = 0; i < n; i++) {
        uint32_t k = s + i;
        if (out) { out[i] = k < 8 ? d->vb[k].b : NULL; ref(out[i]); }
        if (strides) strides[i] = k < 8 ? d->vb[k].stride : 0;
        if (offsets) offsets[i] = k < 8 ? d->vb[k].offset : 0;
    }
}
static void WINAPI IAGetIndexBuffer(context_t *ctx, buffer_t **out, uint32_t *fmt, uint32_t *off) {
    device_t *d = ctx->c.dev;
    if (out) { *out = d->ib; ref(*out); }
    if (fmt) *fmt = d->ib_format;
    if (off) *off = d->ib_offset;
}
static uint32_t WINAPI CtxGetType(context_t *ctx) { (void)ctx; return 0; }
static uint32_t WINAPI CtxGetContextFlags(context_t *ctx) { (void)ctx; return 0; }

/* ---------------- texture sampling (callbacks for the interpreter) ---------------- */
typedef struct { device_t *d; } sctx_t;
static int wrap(int i, int n, uint32_t mode, bool *border) {
    switch (mode) {
    case 1: i %= n; return i < 0 ? i + n : i;                                      /* wrap */
    case 2: { int p = 2 * n; i %= p; if (i < 0) i += p; return i < n ? i : p - 1 - i; }   /* mirror */
    case 4: if (i < 0 || i >= n) *border = true; return CLAMP(i, 0, n - 1);        /* border */
    default: return CLAMP(i, 0, n - 1);                                            /* clamp */
    }
}
static void fetch(tex_t *t, const sampler_desc_t *sd, int x, int y, float *o) {
    bool border = false;
    uint32_t au = sd ? sd->au : 3, av = sd ? sd->av : 3;
    x = wrap(x, t->d.w, au, &border); y = wrap(y, t->d.h, av, &border);
    if (border) { for (int i = 0; i < 4; i++) o[i] = sd->border[i]; return; }
    const uint8_t *p = texel(t, x, y);
    if (t->d.format == F_RGBA8 || t->d.format == F_RGBA8_SRGB) { const float k = 1 / 255.0f; o[0] = p[0] * k; o[1] = p[1] * k; o[2] = p[2] * k; o[3] = p[3] * k; return; }
    read_px(t->d.format, p, o);
}
/* Sampling coordinates are finite and clamped to +/-1e6 by cb_sample. Avoid
 * x87 control-word changes for C float-to-int casts on the no-SSE x86 build. */
static inline int sample_floor(float x) {
#ifdef __SSE2__
    int n = (int)x; return n - (x < n);
#else
    union { float f; uint32_t u; } b = { x };
    unsigned magnitude = b.u & 0x7FFFFFFFu, sign = b.u >> 31;
    int e = (int)(magnitude >> 23) - 127;
    if (e < 0) return sign && magnitude ? -1 : 0;
    unsigned shift = 23 - e, n = (0x800000u | (magnitude & 0x7FFFFFu)) >> shift;
    return sign ? -(int)n - ((magnitude & ((1u << shift) - 1)) != 0) : (int)n;
#endif
}
static void cb_sample(void *ctx, int ti, int si, const float *uv, float lod, float *out) {
    (void)lod;
    device_t *d = ((sctx_t *)ctx)->d;
    view_t *v = ti >= 0 && ti < 16 ? d->srv[ti] : NULL;
    if (!v || !v->tex) { out[0] = out[1] = out[2] = 0; out[3] = 0; return; }
    tex_t *t = v->tex;
    sampler_t *sm = si >= 0 && si < 16 ? d->smp[si] : NULL;
    const sampler_desc_t *sd = sm ? &sm->d : NULL;
    bool linear = sd ? (sd->filter & 0x04) || sd->filter == 0x55 : true;
    float fx = uv[0] * t->d.w - 0.5f, fy = uv[1] * t->d.h - 0.5f;
    if (fx != fx) fx = 0;
    if (fy != fy) fy = 0;
    fx = CLAMP(fx, -1e6f, 1e6f); fy = CLAMP(fy, -1e6f, 1e6f);
    if (!linear) {
        fetch(t, sd, sample_floor(fx + .5f), sample_floor(fy + .5f), out); return;
    }
    int x0 = sample_floor(fx), y0 = sample_floor(fy);
    float ax = fx - x0, ay = fy - y0, p[4][4];
    fetch(t, sd, x0, y0, p[0]); fetch(t, sd, x0 + 1, y0, p[1]); fetch(t, sd, x0, y0 + 1, p[2]); fetch(t, sd, x0 + 1, y0 + 1, p[3]);
    for (int i = 0; i < 4; i++) {
        float top = p[0][i] + (p[1][i] - p[0][i]) * ax, bot = p[2][i] + (p[3][i] - p[2][i]) * ax;
        out[i] = top + (bot - top) * ay;
    }
}
static void cb_load(void *ctx, int ti, const int32_t *xy, float *out) {
    device_t *d = ((sctx_t *)ctx)->d;
    view_t *v = ti >= 0 && ti < 16 ? d->srv[ti] : NULL;
    out[0] = out[1] = out[2] = out[3] = 0;
    if (!v || !v->tex || xy[0] < 0 || xy[1] < 0 || xy[0] >= (int)v->tex->d.w || xy[1] >= (int)v->tex->d.h) return;
    read_px(v->tex->d.format, texel(v->tex, xy[0], xy[1]), out);
}
static void cb_size(void *ctx, int ti, uint32_t *out) {
    device_t *d = ((sctx_t *)ctx)->d;
    view_t *v = ti >= 0 && ti < 16 ? d->srv[ti] : NULL;
    if (v && v->tex) { out[0] = v->tex->d.w; out[1] = v->tex->d.h; out[2] = 1; out[3] = v->tex->d.mips; }
}

/* ---------------- drawing ---------------- */
#define MAXV 32                                     /* interpolated vec4s between the shaders */
typedef struct { float pos[4]; vec4_t var[MAXV]; } pv_t;  /* a vertex after the vertex shader */
typedef struct {
    device_t *d;
    dxbc_env_t vs_env, ps_env; sctx_t sctx;
    dxbc_exec_t vs_exec, ps_exec;
    vec4_t vs_in[DX_MAX_REG], vs_out[DX_MAX_REG], ps_in[DX_MAX_REG], ps_out[DX_MAX_REG];
    int pos_reg;                                    /* VS output holding SV_Position */
    int nvar; int vs_reg[MAXV], ps_reg[MAXV];       /* VS output -> PS input */
    uint8_t var_mask[MAXV], interpolation[MAXV];
    uint8_t var_src[MAXV][4];
    vec4_t flat[MAXV];
    pv_t poly[2][12];
    int ps_pos_reg, ps_face_reg, target_reg;
    int ps_prim_reg, target_type;
    tex_t *rt, *ds;
    rect_t clip;
    float vx, vy, vw, vh, vminz, vmaxz;
    bool cull_back, cull_front, front_ccw, depth_on, depth_write, blend;
    bool writes_depth;
    uint8_t color_mask;
    uint32_t depth_func;
    const blend_desc_t *bd;
} pipe_t;

static void env_for(pipe_t *P, dxbc_env_t *e, buffer_t **cbs) {
    memset(e, 0, sizeof *e);
    for (int i = 0; i < 14; i++) if (cbs[i]) { e->cb[i] = (const vec4_t *)cbs[i]->data; e->cb_rows[i] = cbs[i]->d.bytes / 16; }
    e->ctx = &P->sctx; e->sample = cb_sample; e->load = cb_load; e->size = cb_size;
}
static bool vertex_inputs(pipe_t *P, uint32_t index, uint32_t instance, vec4_t *in) {
    device_t *d = P->d;
    layout_t *l = d->layout;
    for (int k = 0; l && k < l->n; k++) {
        layout_elem_t *e = &l->e[k];
        if (e->reg < 0 || e->reg >= DX_MAX_REG) continue;
        if (e->sysval == 6) { in[e->reg].u[0] = index; continue; }
        if (e->sysval == 8) { in[e->reg].u[0] = instance; continue; }
        buffer_t *b = d->vb[e->slot].b;
        if (!b) continue;
        uint32_t element = e->instance ? (e->step ? instance / e->step : 0) : index;
        uint64_t at = (uint64_t)d->vb[e->slot].offset + (uint64_t)element * d->vb[e->slot].stride + e->offset;
        if (at > b->d.bytes || (uint32_t)fmt_bytes(e->format) > b->d.bytes - at) return false;
        vec4_t value; read_attr(e->format, b->data + at, &value);
        int component = 0;
        for (int i = 0; i < 4; i++) if (e->mask & (1u << i)) in[e->reg].u[i] = value.u[component++];
    }
    return true;
}
static bool run_vs(pipe_t *P, uint32_t index, uint32_t instance, pv_t *o) {
    vec4_t *out = P->vs_out;
    if (!vertex_inputs(P, index, instance, P->vs_in)) return false;
    if (!dxbc_exec_run(&P->vs_exec)) return false;
    memcpy(o->pos, out[P->pos_reg].f, 16);
    for (int k = 0; k < P->nvar; k++) for (int i = 0; i < 4; i++) if (P->var_mask[k] & (1u << i))
        o->var[k].u[i] = out[P->vs_reg[k]].u[P->var_src[k][i]];
    return true;
}

static float blend_factor(uint32_t f, int ch, const float *s, const float *dst) {
    switch (f) {
    case 1: return 0; case 2: return 1;
    case 3: return s[ch]; case 4: return 1 - s[ch];
    case 5: return s[3]; case 6: return 1 - s[3];
    case 7: return dst[3]; case 8: return 1 - dst[3];
    case 9: return dst[ch]; case 10: return 1 - dst[ch];
    case 11: { float a = s[3], b = 1 - dst[3]; return ch == 3 ? 1 : (a < b ? a : b); }
    }
    return 1;
}
static float blend_op(uint32_t op, float a, float b) {
    switch (op) { case 2: return a - b; case 3: return b - a; case 4: return a < b ? a : b; case 5: return a > b ? a : b; }
    return a + b;
}
static bool depth_pass(uint32_t f, float z, float cur) {
    switch (f) {
    case 1: return false; case 2: return z < cur; case 3: return z == cur; case 4: return z <= cur;
    case 5: return z > cur; case 6: return z != cur; case 7: return z >= cur;
    }
    return true;
}
static float quantized_depth(pipe_t *P,float z) {
    /* Match a D24 GPU readback during later unsupported/CPU draws, including
     * EQUAL/LESS_EQUAL. D32F never uses the reduced-precision hardware path. */
    if(!P->ds||!P->ds->gpu_depth24||!(z>=0&&z<=1)||z==1)return z;
    uint32_t n=(uint32_t)((double)z*16777215.0+.5);return (float)((double)n/16777215.0);
}

/* screen-space vertex: position, 1/w and varyings divided by w */
typedef struct { float x, y, z, iw; vec4_t v[MAXV]; } sv_t;
typedef struct { float origin, dx, dy, value; float *input; bool perspective; } plane_t;
static plane_t make_plane(float a, float b, float c, float w0, float w1, float dx0, float dx1, float dy0, float dy1) {
    return (plane_t){ c + w0 * (a - c) + w1 * (b - c), dx0 * (a - c) + dx1 * (b - c), dy0 * (a - c) + dy1 * (b - c) };
}
static int64_t floor_div(int64_t a, int64_t positive_b) { return a >= 0 ? a / positive_b : -1 - ((-1 - a) / positive_b); }
static void write_fragment(pipe_t *P, int x, int y) {
    if (!P->rt || !P->color_mask) return;
    uint8_t *dst = texel(P->rt, x, y);
    vec4_t *value = &P->ps_out[P->target_reg];
    if (P->target_type == 1) {
        if (P->rt->d.format == F_R32_UINT) { if (P->color_mask & 1) *(uint32_t *)dst = value->u[0]; }
        else for (int i = 0; i < 4; i++) if (P->color_mask & (1u << i)) dst[i] = MIN(value->u[i], 255u);
        return;
    }
    const float *s = value->f;
    float col[4];
    if (P->blend) {
        float dc[4]; read_px(P->rt->d.format, dst, dc);
        const rt_blend_desc_t *bd = &P->bd->rt[0];
        for (int i = 0; i < 3; i++) col[i] = blend_op(bd->op, s[i] * blend_factor(bd->src, i, s, dc), dc[i] * blend_factor(bd->dst, i, s, dc));
        col[3] = blend_op(bd->op_a, s[3] * blend_factor(bd->src_a, 3, s, dc), dc[3] * blend_factor(bd->dst_a, 3, s, dc));
    } else for (int i = 0; i < 4; i++) col[i] = s[i];
    if (P->color_mask != 15) { float dc[4]; read_px(P->rt->d.format, dst, dc); for (int i = 0; i < 4; i++) if (!(P->color_mask & (1u << i))) col[i] = dc[i]; }
    write_px(P->rt->d.format, dst, col);
}
static void shade_triangle(pipe_t *P, const sv_t *a, const sv_t *b, const sv_t *c) {
    float area = (b->x - a->x) * (c->y - a->y) - (c->x - a->x) * (b->y - a->y);
    if (area == 0 || area != area) return;
    bool cw = area > 0;                             /* clockwise on screen (y grows downwards) */
    bool front = P->front_ccw ? !cw : cw;
    if ((front && P->cull_front) || (!front && P->cull_back)) return;
    if (!cw) { const sv_t *swap = b; b = c; c = swap; area = -area; }
    int x0 = (int)floorf_(MAX((float)P->clip.x, MIN(a->x, MIN(b->x, c->x))));
    int x1 = (int)ceilf_(MIN((float)(P->clip.x + P->clip.w), MAX(a->x, MAX(b->x, c->x))));
    int y0 = (int)floorf_(MAX((float)P->clip.y, MIN(a->y, MIN(b->y, c->y))));
    int y1 = (int)ceilf_(MIN((float)(P->clip.y + P->clip.h), MAX(a->y, MAX(b->y, c->y))));
    if (x0 >= x1 || y0 >= y1) return;
    /* Eight subpixel bits and a top-left rule give shared edges one owner.
     * Solve three half-planes per row, not three coverage tests per pixel. */
    const sv_t *v[3] = { a, b, c };
    int64_t fx[3], fy[3], edge[3], ex[3], ey[3];
    for (int i = 0; i < 3; i++) { fx[i] = (int64_t)floorf_(v[i]->x * 256 + .5f); fy[i] = (int64_t)floorf_(v[i]->y * 256 + .5f); }
    int64_t fixed_area = (fx[1] - fx[0]) * (fy[2] - fy[0]) - (fx[2] - fx[0]) * (fy[1] - fy[0]);
    if (fixed_area <= 0) return;
    for (int i = 0; i < 3; i++) {
        int j = (i + 1) % 3; int64_t dx = fx[j] - fx[i], dy = fy[j] - fy[i];
        bool top_left = dy < 0 || (!dy && dx > 0);
        ex[i] = -dy * 256; ey[i] = dx * 256;
        edge[i] = dx * ((int64_t)y0 * 256 + 128 - fy[i]) - dy * ((int64_t)x0 * 256 + 128 - fx[i]) - !top_left;
    }
    float inv = 1.0f / area;
    vec4_t *in = P->ps_in, *out = P->ps_out;
    float dx0 = (b->y - c->y) * inv, dx1 = (c->y - a->y) * inv;
    float dy0 = (c->x - b->x) * inv, dy1 = (a->x - c->x) * inv;
    float px = x0 + .5f, py = y0 + .5f;
    float w0 = ((b->x - px) * (c->y - py) - (c->x - px) * (b->y - py)) * inv;
    float w1 = ((c->x - px) * (a->y - py) - (a->x - px) * (c->y - py)) * inv;
    plane_t zplane = make_plane(a->z, b->z, c->z, w0, w1, dx0, dx1, dy0, dy1);
    plane_t iwplane = make_plane(a->iw, b->iw, c->iw, w0, w1, dx0, dx1, dy0, dy1);
    plane_t attrs[MAXV * 4]; int nattrs = 0;
    for (int k = 0; k < P->nvar; k++) for (int i = 0; i < 4; i++) if (P->var_mask[k] & (1u << i)) {
        if (P->interpolation[k] == 1) { in[P->ps_reg[k]].u[i] = P->flat[k].u[i]; continue; }
        plane_t *q = &attrs[nattrs++];
        *q = make_plane(a->v[k].f[i], b->v[k].f[i], c->v[k].f[i], w0, w1, dx0, dx1, dy0, dy1);
        q->input = &in[P->ps_reg[k]].f[i]; q->perspective = P->interpolation[k] != 4;
    }
    if (P->ps_face_reg >= 0) in[P->ps_face_reg].u[0] = front ? ~0u : 0;
    if (P->ps_prim_reg >= 0) in[P->ps_prim_reg].u[0] = P->ps_env.primitive_id;
    for (int y = y0; y < y1; y++) {
        int64_t lo = 0, hi = x1 - x0 - 1;
        for (int i = 0; i < 3; i++) {
            int64_t e = edge[i]; edge[i] += ey[i];
            if (ex[i] > 0) lo = MAX(lo, -floor_div(e, ex[i]));
            else if (ex[i] < 0) hi = MIN(hi, floor_div(e, -ex[i]));
            else if (e < 0) hi = -1;
        }
        if (lo > hi) continue;
        int xs = x0 + (int)lo, xe = x0 + (int)hi + 1;
        float z = zplane.origin + zplane.dy * (y - y0) + zplane.dx * (xs - x0);
        float iw = iwplane.origin + iwplane.dy * (y - y0) + iwplane.dx * (xs - x0);
        for (int i = 0; i < nattrs; i++) attrs[i].value = attrs[i].origin + attrs[i].dy * (y - y0) + attrs[i].dx * (xs - x0);
        for (int x = xs; x < xe; x++) {
            float zv = quantized_depth(P,P->vminz + z * (P->vmaxz - P->vminz));
            float *dz = P->ds ? (float *)texel(P->ds, x, y) : NULL;
            if (z >= 0 && z <= 1 && (!dz || !P->depth_on || P->writes_depth || depth_pass(P->depth_func, zv, *dz))) {
                float w = iw != 0 ? 1.0f / iw : 0;
                for (int i = 0; i < nattrs; i++) *attrs[i].input = attrs[i].value * (attrs[i].perspective ? w : 1);
                if (P->ps_pos_reg >= 0) { vec4_t *r = &in[P->ps_pos_reg]; r->f[0] = x + .5f; r->f[1] = y + .5f; r->f[2] = zv; r->f[3] = iw; }
                if (dxbc_exec_run(&P->ps_exec)) {
                    if (P->writes_depth) zv = quantized_depth(P,out[DX_MAX_REG - 1].f[0]);
                    if (!P->writes_depth || (zv >= 0 && zv <= 1 && (!dz || !P->depth_on || depth_pass(P->depth_func, zv, *dz)))) {
                        if (dz && P->depth_on && P->depth_write) *dz = zv;
                        write_fragment(P, x, y);
                    }
                }
            }
            z += zplane.dx; iw += iwplane.dx;
            for (int i = 0; i < nattrs; i++) attrs[i].value += attrs[i].dx;
        }
    }
}
static void to_screen(pipe_t *P, const pv_t *v, sv_t *s) {
    float iw = 1.0f / v->pos[3];
    s->x = P->vx + (v->pos[0] * iw + 1) * 0.5f * P->vw;
    s->y = P->vy + (1 - v->pos[1] * iw) * 0.5f * P->vh;
    s->z = v->pos[2] * iw;
    s->iw = iw;
    for (int k = 0; k < P->nvar; k++) for (int i = 0; i < 4; i++) if (P->var_mask[k] & (1u << i)) {
        if (P->interpolation[k] == 1) s->v[k].u[i] = v->var[k].u[i];
        else s->v[k].f[i] = v->var[k].f[i] * (P->interpolation[k] == 4 ? 1 : iw);
    }
}
static void lerp_pv(pipe_t *P, const pv_t *a, const pv_t *b, float t, pv_t *o) {
    for (int i = 0; i < 4; i++) o->pos[i] = a->pos[i] + (b->pos[i] - a->pos[i]) * t;
    for (int k = 0; k < P->nvar; k++) {
        float f = P->interpolation[k] == 4 && o->pos[3] != 0 ? t * b->pos[3] / o->pos[3] : t;
        for (int i = 0; i < 4; i++) if (P->var_mask[k] & (1u << i)) {
            if (P->interpolation[k] == 1) o->var[k].u[i] = a->var[k].u[i];
            else o->var[k].f[i] = a->var[k].f[i] + (b->var[k].f[i] - a->var[k].f[i]) * f;
        }
    }
}
static float clip_distance(const pv_t *v, int plane) {
    switch (plane) {
    case 0: return v->pos[2]; case 1: return v->pos[3] - v->pos[2];
    case 2: return v->pos[3] + v->pos[0]; case 3: return v->pos[3] - v->pos[0];
    case 4: return v->pos[3] + v->pos[1]; case 5: return v->pos[3] - v->pos[1];
    default: return v->pos[3] - 1e-6f;
    }
}
/* Homogeneous frustum clipping also bounds screen coordinates before fixed-
 * point conversion. Scratch belongs to the draw, not a shared static array. */
static void draw_triangle(pipe_t *P, const pv_t *a, const pv_t *b, const pv_t *c) {
    const pv_t *in[3] = { a, b, c };
    int n = 0;
    bool all_in = true;
    for (int i = 0; i < 3; i++) {
        for (int k = 0; k < 4; k++) if (!(in[i]->pos[k] > -1e20f && in[i]->pos[k] < 1e20f)) return;
        for (int plane = 0; plane < 7; plane++) if (!(clip_distance(in[i], plane) >= 0)) all_in = false;
    }
    sv_t s[12];
    if (all_in) {
        for (int i = 0; i < 3; i++) to_screen(P, in[i], &s[i]);
        shade_triangle(P, &s[0], &s[1], &s[2]);
        return;
    }
    pv_t *src = P->poly[0], *dst = P->poly[1];
    for (int i = 0; i < 3; i++) src[i] = *in[i];
    n = 3;
    for (int plane = 0; plane < 7; plane++) {
        int m = 0;
        for (int i = 0; i < n; i++) {
            pv_t *p = &src[i], *q = &src[(i + 1) % n];
            float dp = clip_distance(p, plane), dq = clip_distance(q, plane);
            if (dp >= 0) { if (m == 12) return; dst[m++] = *p; }
            if ((dp >= 0) != (dq >= 0)) { if (m == 12) return; lerp_pv(P, p, q, dp / (dp - dq), &dst[m++]); }
        }
        n = m; pv_t *t = src; src = dst; dst = t;
        if (n < 3) return;
    }
    for (int i = 0; i < n; i++) to_screen(P, &src[i], &s[i]);
    for (int i = 1; i + 1 < n; i++) shade_triangle(P, &s[0], &s[i], &s[i + 1]);
}
static bool setup(pipe_t *P, device_t *d) {
    memset(P, 0, sizeof *P);
    P->d = d;
    if (!d->vs || !d->ps) return false;
    if (d->topology != 4 && d->topology != 5) { klog("w32: d3d11: primitive topology %u is not supported", d->topology); return false; }
    P->sctx.d = d;
    env_for(P, &P->vs_env, d->vs_cb); env_for(P, &P->ps_env, d->ps_cb);
    P->rt = d->rtv ? d->rtv->tex : NULL;
    P->ds = d->dsv ? d->dsv->tex : NULL;
    tex_t *size_of = P->rt ? P->rt : P->ds;
    if (!size_of) return false;
    const dxsig_t *vo, *pi, *po;
    int nvo = dxbc_outputs(d->vs->sh, &vo), npi = dxbc_inputs(d->ps->sh, &pi), npo = dxbc_outputs(d->ps->sh, &po);
    P->pos_reg = -1;
    for (int i = 0; i < nvo; i++) if (vo[i].sysval == 1) P->pos_reg = vo[i].reg;
    if (P->pos_reg < 0) { klog("w32: d3d11: the vertex shader writes no SV_Position"); return false; }
    P->ps_pos_reg = P->ps_face_reg = P->ps_prim_reg = -1;
    for (int i = 0; i < npi; i++) {
        if (!dxbc_read_mask(d->ps->sh, pi[i].reg)) continue;
        if (pi[i].sysval == 1) { P->ps_pos_reg = pi[i].reg; continue; }
        if (pi[i].sysval == 9) { P->ps_face_reg = pi[i].reg; continue; }
        if (pi[i].sysval == 7) { P->ps_prim_reg = pi[i].reg; continue; }
        bool linked = false;
        for (int k = 0; k < nvo; k++)
            if (!strcasecmp(vo[k].name, pi[i].name) && vo[k].index == pi[i].index && P->nvar < MAXV) {
                if (vo[k].component_type != pi[i].component_type) return false;
                P->vs_reg[P->nvar] = vo[k].reg; P->ps_reg[P->nvar] = pi[i].reg;
                P->var_mask[P->nvar] = dxbc_read_mask(d->ps->sh, pi[i].reg) & pi[i].mask;
                P->interpolation[P->nvar] = dxbc_interpolation(d->ps->sh, pi[i].reg);
                if (pi[i].component_type != 3 && P->interpolation[P->nvar] != 1) { klog("w32: d3d11: integer varyings require nointerpolation"); return false; }
                int from = 0;
                for (int to = 0; to < 4; to++) if (pi[i].mask & (1u << to)) {
                    while (from < 4 && !(vo[k].mask & (1u << from))) from++;
                    if (from == 4) { klog("w32: d3d11: varying component mismatch"); return false; }
                    P->var_src[P->nvar][to] = from++;
                }
                P->nvar++;
                linked = true;
                break;
            }
        if (!linked) { klog("w32: d3d11: pixel input %s%u has no vertex output", pi[i].name, pi[i].index); return false; }
    }
    P->target_reg = -1; P->target_type = 3;
    for (int i = 0; i < npo; i++) if (!strncasecmp(po[i].name, "SV_Target", 9) && po[i].index == 0) { P->target_reg = po[i].reg; P->target_type = po[i].component_type; }
    bool integer_target = P->rt && (P->rt->d.format == F_RGBA8_UINT || P->rt->d.format == F_R32_UINT);
    if (P->rt && P->target_reg >= 0 && (P->target_type == 2 || ((P->target_type == 1) != integer_target))) { klog("w32: d3d11: pixel output/render target type mismatch (signed targets are not implemented)"); return false; }
    viewport_t vp = d->vp;
    if (!d->vp_set) vp = (viewport_t){ 0, 0, (float)size_of->d.w, (float)size_of->d.h, 0, 1 };
    if (!(vp.w > 0 && vp.h > 0) || vp.w > 16384 || vp.h > 16384 || !(vp.x >= -1048576 && vp.x <= 1048576) || !(vp.y >= -1048576 && vp.y <= 1048576) || !(vp.minz >= 0 && vp.maxz <= 1 && vp.minz <= vp.maxz)) return false;
    P->vx = vp.x; P->vy = vp.y; P->vw = vp.w; P->vh = vp.h; P->vminz = vp.minz; P->vmaxz = vp.maxz;
    P->clip = rect_intersect(R((int)vp.x, (int)vp.y, (int)vp.w, (int)vp.h), R(0, 0, size_of->d.w, size_of->d.h));
    if (P->ds && P->rt && (P->ds->d.w < P->rt->d.w || P->ds->d.h < P->rt->d.h)) P->clip = rect_intersect(P->clip, R(0, 0, P->ds->d.w, P->ds->d.h));
    uint32_t cull = d->rs ? d->rs->d.cull : 3;
    P->cull_back = cull == 3; P->cull_front = cull == 2;
    P->front_ccw = d->rs && d->rs->d.front_ccw;
    P->depth_on = d->ds ? d->ds->d.enable != 0 : true;
    P->depth_write = d->ds ? d->ds->d.write_mask != 0 : true;
    P->depth_func = d->ds ? d->ds->d.func : 2;
    const rt_blend_desc_t *rtb = d->bs ? &d->bs->d.rt[0] : NULL;
    P->blend = rtb && rtb->enable;
    if (integer_target && P->blend) { klog("w32: d3d11: integer render targets do not support blending"); return false; }
    P->color_mask = P->target_reg < 0 ? 0 : rtb ? rtb->mask & 15 : 15;
    P->bd = d->bs ? &d->bs->d : NULL;
    P->writes_depth = dxbc_writes_depth(d->ps->sh);
    if (P->clip.w <= 0 || P->clip.h <= 0) return false;
    return true;
}
static void free_pipe(pipe_t *P) { dxbc_exec_fini(&P->vs_exec); dxbc_exec_fini(&P->ps_exec); kfree(P); }
static shader_gpu_t *gpu_program(shader_t *s, const dxbc_shader_t *vs, uint64_t link) {
    if (!s->gpu_tried || s->gpu_link != link) {
        shader_gpu_free(s->gpu); s->gpu = NULL; s->gpu_tried = true; s->gpu_link = link;
        char error[128]; s->gpu = shader_gpu_compile(s->sh, vs, error, sizeof error);
        if (!s->gpu) klog("w32: d3d11: %s", error);
    }
    return s->gpu;
}
static bool draw_gpu(pipe_t *P, uint32_t count, const void *idx, int idx32, int32_t base, uint32_t first, uint32_t instance, uint32_t lo, uint32_t span) {
    device_t *d = P->d;
    if (d->force_cpu || !gpu3d_available() || !P->rt || P->target_type != 3 || P->writes_depth ||
        (P->rt->d.format != F_RGBA8 && P->rt->d.format != F_BGRA8) ||
        P->rt->d.w > 2048 || P->rt->d.h > 2048 || span > 65536 || count > 196608 ||
        P->vx < 0 || P->vy < 0 || P->clip.x != (int)P->vx || P->clip.y != (int)P->vy ||
        P->clip.w != (int)P->vw || P->clip.h != (int)P->vh || P->ps_pos_reg >= 0 || P->ps_face_reg >= 0 || P->ps_prim_reg >= 0) return false;
    if (P->ds && (P->ds->d.w != P->rt->d.w || P->ds->d.h != P->rt->d.h || (P->ds->d.format != F_D32F && P->ds->d.format != F_D24S8))) return false;
    if(P->ds&&P->ds->d.format==F_D32F&&!gpu3d_float_depth())return false;
    if (d->ds && d->ds->d.stencil) return false;
    if (d->rs && (d->rs->d.fill != 3 || d->rs->d.bias || d->rs->d.bias_clamp != 0 || d->rs->d.slope_bias != 0 ||
        !d->rs->d.depth_clip || d->rs->d.scissor || d->rs->d.ms || d->rs->d.aa)) return false;
    for (int i = 0; i < P->nvar; i++) if (P->interpolation[i] != 2) return false;
    if (d->bs && (d->bs->d.a2c || (P->blend && (d->bs->d.rt[0].src < 1 || d->bs->d.rt[0].src > 11 || d->bs->d.rt[0].dst < 1 || d->bs->d.rt[0].dst > 11 ||
        d->bs->d.rt[0].src_a < 1 || d->bs->d.rt[0].src_a > 11 || d->bs->d.rt[0].dst_a < 1 || d->bs->d.rt[0].dst_a > 11 ||
        d->bs->d.rt[0].op < 1 || d->bs->d.rt[0].op > 3 || d->bs->d.rt[0].op_a < 1 || d->bs->d.rt[0].op_a > 3)))) return false;
    shader_gpu_t *vs = gpu_program(d->vs, NULL, 0);
    if (!vs || !vs->ninputs) return false;
    shader_gpu_t *ps = gpu_program(d->ps, d->vs->sh, vs->link_key);
    if (!ps) return false;
    for (int i = 0; i < ps->ntextures; i++) {
        view_t *v = d->srv[ps->texture[i].texture]; sampler_t *sm = d->smp[ps->texture[i].sampler];
        if (!v || !v->tex || v->tex == P->rt || v->tex == P->ds || (v->tex->d.format != F_RGBA8 && v->tex->d.format != F_BGRA8)) return false;
        if (sm) {
            if ((sm->d.filter != 0 && sm->d.filter != 0x15) || sm->d.au < 1 || sm->d.au > 4 || sm->d.av < 1 || sm->d.av > 4) return false;
            /* Border colours are packed to 8-bit clamped ARGB below; backends
             * that cannot represent arbitrary border colours reject the draw. */
        }
    }
    typedef struct { gpu3d_draw_t draw; float vs_const[256][4], ps_const[224][4]; } data_t;
    size_t vb = (size_t)span * vs->ninputs * 16, ib = (size_t)count * 2;
    if (vb + ib + (size_t)P->rt->d.w * P->rt->d.h * (P->ds ? 8 : 4) > 16u * 1024 * 1024) return false;
    data_t *data = kzalloc(sizeof *data + vb + ib);
    if (!data) return false;
    float *vertices = (float *)(data + 1); uint16_t *indices = (uint16_t *)((uint8_t *)vertices + vb);
    vec4_t in[DX_MAX_REG];
    for (uint32_t i = 0; i < span; i++) {
        memset(in, 0, sizeof in);
        if (!vertex_inputs(P, lo + i, instance, in)) { kfree(data); return false; }
        for (int k = 0; k < vs->ninputs; k++) memcpy(vertices + ((size_t)i * vs->ninputs + k) * 4, &in[vs->input_reg[k]], 16);
    }
    for (uint32_t i = 0; i < count; i++) {
        uint32_t k = idx ? (idx32 ? ((const uint32_t *)idx)[i] : ((const uint16_t *)idx)[i]) + base : first + i;
        if (k < lo || k - lo >= span) { kfree(data); return false; } indices[i] = k - lo;
    }
    gpu3d_draw_t *r = &data->draw;
    r->width = P->rt->d.w; r->height = P->rt->d.h; r->color_pitch = P->rt->pitch; r->color = P->rt->data; r->bgra = P->rt->d.format == F_BGRA8;
    if (P->ds) { r->depth = (float *)P->ds->data; r->depth_pitch = P->ds->pitch; }
    r->vertices = vertices; r->nvertices = span; r->input_slots = vs->ninputs; r->input_mask = (1u << vs->ninputs) - 1;
    r->indices = indices; r->nindices = count; r->strip = d->topology == 5;
    r->vx = P->vx; r->vy = P->vy; r->vw = P->vw; r->vh = P->vh; r->minz = P->vminz; r->maxz = P->vmaxz;
    r->depth_test = P->depth_on; r->depth_write = P->depth_write; r->depth_func = P->depth_func;
    r->cull = d->rs ? d->rs->d.cull : 3; r->front_ccw = P->front_ccw; r->color_mask = P->color_mask; r->blend = P->blend;
    r->src_blend = r->src_alpha = 2; r->dst_blend = r->dst_alpha = 1; r->blend_op = r->alpha_op = 1;
    if (P->blend) { const rt_blend_desc_t *b = &P->bd->rt[0]; r->src_blend = b->src; r->dst_blend = b->dst; r->blend_op = b->op; r->src_alpha = b->src_a; r->dst_alpha = b->dst_a; r->alpha_op = b->op_a; }
    shader_gpu_constants(vs, &P->vs_env, data->vs_const, P->vw, P->vh);
    shader_gpu_constants(ps, &P->ps_env, data->ps_const, P->vw, P->vh);
    r->vs = (gpu3d_stage_t){ vs->words, vs->nwords, vs->serial, data->vs_const, 256 };
    r->ps = (gpu3d_stage_t){ ps->words, ps->nwords, ps->serial, data->ps_const, ps->ncb };
    r->ntextures = ps->ntextures;
    for (int i = 0; i < ps->ntextures; i++) {
        tex_t *t = d->srv[ps->texture[i].texture]->tex; sampler_t *sm = d->smp[ps->texture[i].sampler];
        gpu3d_texture_t *g = &r->texture[i]; g->data = t->data; g->width = t->d.w; g->height = t->d.h; g->pitch = t->pitch; g->bgra = t->d.format == F_BGRA8;
        g->address_u = sm ? sm->d.au : 3; g->address_v = sm ? sm->d.av : 3; g->linear = !sm || sm->d.filter == 0x15;
        if (sm) g->border = ((uint32_t)to8(sm->d.border[3]) << 24) | ((uint32_t)to8(sm->d.border[0]) << 16) | ((uint32_t)to8(sm->d.border[1]) << 8) | to8(sm->d.border[2]);
    }
    bool ok = gpu3d_draw(r); kfree(data);
    if(ok&&P->ds)P->ds->gpu_depth24=!gpu3d_float_depth();
    if (ok && !d->gpu_draws) klog("w32: d3d11: GPU draw path active (%s), fenced readback", gpu3d_name());
    return ok;
}
static void draw(device_t *d, uint32_t count, const void *idx, int idx32, int32_t base, uint32_t first, uint32_t instance) {
    if (count < 3) return;
    pipe_t *P = kmalloc(sizeof(pipe_t));
    if (!P) return;
    if (!setup(P, d)) { free_pipe(P); return; }
    /* vertices go through the vertex shader once each */
    uint32_t lo = 0xFFFFFFFFu, hi = 0;
    for (uint32_t i = 0; i < count; i++) {
        uint32_t k = idx ? (idx32 ? ((const uint32_t *)idx)[i] : ((const uint16_t *)idx)[i]) + base : first + i;
        lo = MIN(lo, k); hi = MAX(hi, k);
    }
    uint32_t span = hi - lo + 1;
    if (!span || span > (1u << 20)) { free_pipe(P); return; }
    if (draw_gpu(P, count, idx, idx32, base, first, instance, lo, span)) { d->last_gpu = true; d->gpu_draws++; free_pipe(P); return; }
    d->last_gpu = false; d->cpu_draws++;
    if (!dxbc_exec_init(&P->vs_exec, d->vs->sh, &P->vs_env, P->vs_in, P->vs_out) ||
        !dxbc_exec_init(&P->ps_exec, d->ps->sh, &P->ps_env, P->ps_in, P->ps_out)) { free_pipe(P); return; }
    pv_t *cache = kmalloc(sizeof(pv_t) * span);
    uint8_t *done = kzalloc(span);
    if (!cache || !done) { kfree(cache); kfree(done); free_pipe(P); return; }
    #define VTX(i, out) do { uint32_t k_ = idx ? (idx32 ? ((const uint32_t *)idx)[i] : ((const uint16_t *)idx)[i]) + base : first + (i); \
        uint32_t s_ = k_ - lo; if (!done[s_]) { done[s_] = run_vs(P, k_, instance, &cache[s_]) ? 1 : 2; } out = done[s_] == 1 ? &cache[s_] : NULL; } while (0)
    uint32_t ntri = d->topology == 4 ? count / 3 : count - 2;
    for (uint32_t t = 0; t < ntri; t++) {
        uint32_t i0, i1, i2;
        if (d->topology == 4) { i0 = t * 3; i1 = i0 + 1; i2 = i0 + 2; }
        else if (t & 1) { i0 = t + 1; i1 = t; i2 = t + 2; }
        else { i0 = t; i1 = t + 1; i2 = t + 2; }
        const pv_t *a, *b, *c;
        VTX(i0, a); VTX(i1, b); VTX(i2, c);
        if (a && b && c) {
            const pv_t *leading = d->topology == 5 && (t & 1) ? b : a;
            for (int k = 0; k < P->nvar; k++) if (P->interpolation[k] == 1) P->flat[k] = leading->var[k];
            P->ps_env.primitive_id = t;
            draw_triangle(P, a, b, c);
        }
    }
    #undef VTX
    kfree(cache); kfree(done); free_pipe(P);
}
static void WINAPI Draw(context_t *ctx, uint32_t count, uint32_t start) { draw(ctx->c.dev, count, NULL, 0, 0, start, 0); }
static void WINAPI DrawIndexed(context_t *ctx, uint32_t count, uint32_t start, int32_t base) {
    device_t *d = ctx->c.dev;
    buffer_t *ib = d->ib;
    if (!ib) return;
    int sz = d->ib_format == F_R32_UINT ? 4 : 2;
    uint64_t off = (uint64_t)d->ib_offset + (uint64_t)start * sz;
    if (off + (uint64_t)count * sz > ib->d.bytes) return;
    draw(d, count, ib->data + off, sz == 4, base, 0, 0);
}
static void WINAPI DrawInstanced(context_t *ctx, uint32_t count, uint32_t instances, uint32_t start, uint32_t first_inst) {
    device_t *d = ctx->c.dev;
    for (uint32_t i = 0; i < instances; i++) draw(d, count, NULL, 0, 0, start, first_inst + i);
}
static void WINAPI DrawIndexedInstanced(context_t *ctx, uint32_t count, uint32_t instances, uint32_t start, int32_t base, uint32_t first_inst) {
    (void)first_inst;
    for (uint32_t i = 0; i < instances; i++) DrawIndexed(ctx, count, start, base);
}
static HRESULT WINAPI SwapGetDevice(swap_t *s, void **out) {
    if (!out) return E_INVALIDARG;
    *out = s->c.dev; ref(*out);
    return S_OK;
}
static void WINAPI ViewGetDesc(com_t *s, void *d) {
    if (!d) return;
    memset(d, 0, 16);
    view_t *v = (view_t *)s;
    uint32_t fmt = v->tex ? v->tex->d.format : 0;
    memcpy(d, &fmt, 4);
    uint32_t dim = s->kind == IF_RTV ? 4 : 3;
    memcpy((uint8_t *)d + 4, &dim, 4);
}

/* ---------------- method tables ---------------- */
#define CHILD(k) { k, "QueryInterface", QueryInterface }, { k, "AddRef", AddRef }, { k, "Release", Release }, { k, "GetDevice", GetDevice }, \
    { k, "GetPrivateData", GetPrivateData }, { k, "SetPrivateData", SetPrivateData }, { k, "SetPrivateDataInterface", SetPrivateDataInterface }
#define DXGIOBJ(k) { k, "QueryInterface", QueryInterface }, { k, "AddRef", AddRef }, { k, "Release", Release }, \
    { k, "GetPrivateData", GetPrivateData }, { k, "SetPrivateData", SetPrivateData }, { k, "SetPrivateDataInterface", SetPrivateDataInterface }, { k, "GetParent", GetParent }
static const impl_t impls[] = {
    DXGIOBJ(IF_SWAP), { IF_SWAP, "GetDevice", SwapGetDevice }, { IF_SWAP, "Present", Present }, { IF_SWAP, "GetBuffer", GetBuffer },
    { IF_SWAP, "SetFullscreenState", SetFullscreenState }, { IF_SWAP, "GetFullscreenState", GetFullscreenState }, { IF_SWAP, "GetDesc", SwapGetDesc },
    { IF_SWAP, "ResizeBuffers", ResizeBuffers }, { IF_SWAP, "ResizeTarget", ResizeTarget }, { IF_SWAP, "GetContainingOutput", GetContainingOutput },
    { IF_SWAP, "GetLastPresentCount", GetLastPresentCount },
    DXGIOBJ(IF_FACTORY), { IF_FACTORY, "EnumAdapters", EnumAdapters }, { IF_FACTORY, "MakeWindowAssociation", MakeWindowAssociation },
    { IF_FACTORY, "GetWindowAssociation", GetWindowAssociation }, { IF_FACTORY, "CreateSwapChain", CreateSwapChain },
    DXGIOBJ(IF_ADAPTER), { IF_ADAPTER, "EnumOutputs", EnumOutputs }, { IF_ADAPTER, "GetDesc", AdapterGetDesc }, { IF_ADAPTER, "CheckInterfaceSupport", CheckInterfaceSupport },
    { IF_DEVICE, "QueryInterface", QueryInterface }, { IF_DEVICE, "AddRef", AddRef }, { IF_DEVICE, "Release", Release },
    { IF_DEVICE, "GetPrivateData", GetPrivateData }, { IF_DEVICE, "SetPrivateData", SetPrivateData }, { IF_DEVICE, "SetPrivateDataInterface", SetPrivateDataInterface },
    { IF_DEVICE, "CreateBuffer", CreateBuffer }, { IF_DEVICE, "CreateTexture2D", CreateTexture2D },
    { IF_DEVICE, "CreateShaderResourceView", CreateShaderResourceView }, { IF_DEVICE, "CreateRenderTargetView", CreateRenderTargetView },
    { IF_DEVICE, "CreateDepthStencilView", CreateDepthStencilView }, { IF_DEVICE, "CreateInputLayout", CreateInputLayout },
    { IF_DEVICE, "CreateVertexShader", CreateVertexShader }, { IF_DEVICE, "CreateGeometryShader", CreateGeometryShader },
    { IF_DEVICE, "CreatePixelShader", CreatePixelShader }, { IF_DEVICE, "CreateBlendState", CreateBlendState },
    { IF_DEVICE, "CreateDepthStencilState", CreateDepthStencilState }, { IF_DEVICE, "CreateRasterizerState", CreateRasterizerState },
    { IF_DEVICE, "CreateSamplerState", CreateSamplerState }, { IF_DEVICE, "CheckFormatSupport", CheckFormatSupport },
    { IF_DEVICE, "CheckMultisampleQualityLevels", CheckMultisampleQualityLevels }, { IF_DEVICE, "CheckFeatureSupport", CheckFeatureSupport },
    { IF_DEVICE, "GetFeatureLevel", GetFeatureLevel }, { IF_DEVICE, "GetCreationFlags", GetCreationFlags },
    { IF_DEVICE, "GetDeviceRemovedReason", GetDeviceRemovedReason }, { IF_DEVICE, "GetImmediateContext", GetImmediateContext },
    { IF_DEVICE, "SetExceptionMode", SetExceptionMode }, { IF_DEVICE, "GetExceptionMode", GetExceptionMode },
    CHILD(IF_CONTEXT),
    { IF_CONTEXT, "VSSetConstantBuffers", VSSetConstantBuffers }, { IF_CONTEXT, "PSSetShaderResources", PSSetShaderResources },
    { IF_CONTEXT, "PSSetShader", PSSetShader }, { IF_CONTEXT, "PSSetSamplers", PSSetSamplers }, { IF_CONTEXT, "VSSetShader", VSSetShader },
    { IF_CONTEXT, "DrawIndexed", DrawIndexed }, { IF_CONTEXT, "Draw", Draw }, { IF_CONTEXT, "Map", CtxMap }, { IF_CONTEXT, "Unmap", CtxUnmap },
    { IF_CONTEXT, "PSSetConstantBuffers", PSSetConstantBuffers }, { IF_CONTEXT, "IASetInputLayout", IASetInputLayout },
    { IF_CONTEXT, "IASetVertexBuffers", IASetVertexBuffers }, { IF_CONTEXT, "IASetIndexBuffer", IASetIndexBuffer },
    { IF_CONTEXT, "DrawIndexedInstanced", DrawIndexedInstanced }, { IF_CONTEXT, "DrawInstanced", DrawInstanced },
    { IF_CONTEXT, "GSSetConstantBuffers", GSSetConstantBuffers }, { IF_CONTEXT, "GSSetShader", GSSetShader },
    { IF_CONTEXT, "IASetPrimitiveTopology", IASetPrimitiveTopology }, { IF_CONTEXT, "VSSetShaderResources", VSSetShaderResources },
    { IF_CONTEXT, "VSSetSamplers", VSSetSamplers }, { IF_CONTEXT, "GSSetShaderResources", GSSetShaderResources },
    { IF_CONTEXT, "GSSetSamplers", GSSetSamplers }, { IF_CONTEXT, "OMSetRenderTargets", OMSetRenderTargets },
    { IF_CONTEXT, "OMSetBlendState", OMSetBlendState }, { IF_CONTEXT, "OMSetDepthStencilState", OMSetDepthStencilState },
    { IF_CONTEXT, "RSSetState", RSSetState }, { IF_CONTEXT, "RSSetViewports", RSSetViewports }, { IF_CONTEXT, "RSSetScissorRects", RSSetScissorRects },
    { IF_CONTEXT, "CopySubresourceRegion", CopySubresourceRegion }, { IF_CONTEXT, "CopyResource", CopyResource },
    { IF_CONTEXT, "UpdateSubresource", UpdateSubresource }, { IF_CONTEXT, "ClearRenderTargetView", ClearRenderTargetView },
    { IF_CONTEXT, "ClearDepthStencilView", ClearDepthStencilView }, { IF_CONTEXT, "GenerateMips", GenerateMips },
    { IF_CONTEXT, "VSGetConstantBuffers", VSGetConstantBuffers }, { IF_CONTEXT, "PSGetShaderResources", PSGetShaderResources },
    { IF_CONTEXT, "PSGetShader", PSGetShader }, { IF_CONTEXT, "PSGetSamplers", PSGetSamplers }, { IF_CONTEXT, "VSGetShader", VSGetShader },
    { IF_CONTEXT, "PSGetConstantBuffers", PSGetConstantBuffers }, { IF_CONTEXT, "IAGetInputLayout", IAGetInputLayout },
    { IF_CONTEXT, "IAGetVertexBuffers", IAGetVertexBuffers }, { IF_CONTEXT, "IAGetIndexBuffer", IAGetIndexBuffer },
    { IF_CONTEXT, "IAGetPrimitiveTopology", IAGetPrimitiveTopology }, { IF_CONTEXT, "OMGetRenderTargets", OMGetRenderTargets },
    { IF_CONTEXT, "OMGetBlendState", OMGetBlendState }, { IF_CONTEXT, "OMGetDepthStencilState", OMGetDepthStencilState },
    { IF_CONTEXT, "RSGetState", RSGetState }, { IF_CONTEXT, "RSGetViewports", RSGetViewports }, { IF_CONTEXT, "RSGetScissorRects", RSGetScissorRects },
    { IF_CONTEXT, "ClearState", ClearState }, { IF_CONTEXT, "Flush", Flush }, { IF_CONTEXT, "GetType", CtxGetType },
    { IF_CONTEXT, "GetContextFlags", CtxGetContextFlags },
    CHILD(IF_BUFFER), { IF_BUFFER, "GetType", GetType }, { IF_BUFFER, "SetEvictionPriority", SetEvictionPriority },
    { IF_BUFFER, "GetEvictionPriority", GetEvictionPriority }, { IF_BUFFER, "GetDesc", BufGetDesc },
    CHILD(IF_TEX2D), { IF_TEX2D, "GetType", GetType }, { IF_TEX2D, "SetEvictionPriority", SetEvictionPriority },
    { IF_TEX2D, "GetEvictionPriority", GetEvictionPriority }, { IF_TEX2D, "GetDesc", TexGetDesc },
    CHILD(IF_RTV), { IF_RTV, "GetResource", ViewGetResource }, { IF_RTV, "GetDesc", ViewGetDesc },
    CHILD(IF_DSV), { IF_DSV, "GetResource", ViewGetResource }, { IF_DSV, "GetDesc", ViewGetDesc },
    CHILD(IF_SRV), { IF_SRV, "GetResource", ViewGetResource }, { IF_SRV, "GetDesc", ViewGetDesc },
    CHILD(IF_VS), CHILD(IF_PS), CHILD(IF_GS), CHILD(IF_LAYOUT),
    CHILD(IF_SAMPLER), { IF_SAMPLER, "GetDesc", StateGetDesc }, CHILD(IF_RAST), { IF_RAST, "GetDesc", StateGetDesc },
    CHILD(IF_DEPTH), { IF_DEPTH, "GetDesc", StateGetDesc }, CHILD(IF_BLEND), { IF_BLEND, "GetDesc", StateGetDesc },
};
static void build_vtables(void) {
    if (vt_ready) return;
    for (unsigned i = 0; i < ARRAY_LEN(methods); i++) {
        const method_t *m = &methods[i];
        void *fn = stubs[MIN(m->nargs, 10)];
        for (unsigned k = 0; k < ARRAY_LEN(impls); k++) if (impls[k].iface == m->iface && !strcmp(impls[k].name, m->name)) { fn = impls[k].fn; break; }
        if (m->index < 128) vtables[m->iface][m->index] = fn;
    }
    vt_ready = true;
}

/* ---------------- exports ---------------- */
static uint32_t pick_feature_level(const uint32_t *levels, uint32_t count) {
    if (!levels || !count) return 0xb000;
    uint32_t best = 0;
    for (uint32_t i = 0; i < count; i++) if (levels[i] >= 0xa000 && levels[i] <= 0xb000 && levels[i] > best) best = levels[i];
    return best;
}
static HRESULT new_device(device_t **out, bool force_cpu, uint32_t feature_level, uint32_t flags) {
    if (!accel3d) { klog("w32: Direct3D 11 device refused: 3D acceleration is turned off"); return DXGI_ERROR_UNSUPPORTED; }
    device_t *d = com_new(IF_DEVICE, sizeof(device_t), NULL);
    if (!d) return E_OUTOFMEMORY;
    d->c.dev = d;
    d->force_cpu = force_cpu;
    d->feature_level = feature_level;
    d->creation_flags = flags;
    d->sample_mask = 0xFFFFFFFFu;
    context_t *ctx = com_new(IF_CONTEXT, sizeof(context_t), d);
    if (!ctx) { Release(&d->c); return E_OUTOFMEMORY; }
    d->immediate = ctx;
    d3d11_track(d, true);
    if (!wrld_dxgi_swap_hook) wrld_dxgi_swap_hook = d3d11_dxgi_swap_hook;
    *out = d;
    return S_OK;
}
static HRESULT WINAPI D3D11CreateDevice(void *adapter, uint32_t driver_type, uintptr_t software, uint32_t flags,
                                        const uint32_t *levels, uint32_t level_count, uint32_t sdk_version,
                                        device_t **device, uint32_t *feature_level, context_t **context) {
    (void)adapter; (void)software; (void)sdk_version;
    if (device) *device = NULL;
    if (context) *context = NULL;
    if (feature_level) *feature_level = 0;
    uint32_t fl = pick_feature_level(levels, level_count);
    if (!fl) return E_INVALIDARG;
    bool force_cpu = driver_type == 2 || driver_type == 5;
    device_t *d = NULL;
    HRESULT hr = new_device(&d, force_cpu, fl, flags);
    if (hr) return hr;
    if (feature_level) *feature_level = fl;
    if (context) { context_t *ctx = d->immediate; ref(&ctx->c); *context = ctx; }
    if (device) *device = d; else Release(&d->c);
    return S_OK;
}
static HRESULT WINAPI D3D11CreateDeviceAndSwapChain(void *adapter, uint32_t driver_type, uintptr_t software, uint32_t flags,
                                                    const uint32_t *levels, uint32_t level_count, uint32_t sdk_version, swap_desc_t *sd,
                                                    swap_t **swap, device_t **device, uint32_t *feature_level, context_t **context) {
    if (swap) *swap = NULL;
    device_t *d = NULL; context_t *ctx = NULL; uint32_t fl = 0;
    HRESULT hr = D3D11CreateDevice(adapter, driver_type, software, flags, levels, level_count, sdk_version, &d, &fl, &ctx);
    if (hr) return hr;
    swap_t *s = NULL;
    if (sd) {
        hr = make_swapchain(d, sd, &s);
        if (hr) { if (ctx) Release(&ctx->c); Release(&d->c); return hr; }
    }
    if (feature_level) *feature_level = fl;
    if (swap) *swap = s; else if (s) Release(&s->c);
    if (device) *device = d; else Release(&d->c);
    if (context) *context = ctx; else if (ctx) Release(&ctx->c);
    return S_OK;
}
/* Optional WRLD diagnostics, not new Direct3D feature levels. */
static const char *WINAPI WRLDGetD3D11Backend(device_t *d) {
    if (!d || d->force_cpu) return "native CPU";
    return d->last_gpu ? gpu3d_name() : "native CPU (fallback)";
}
static void WINAPI WRLDGetD3D11DrawStats(device_t *d, uint32_t *gpu, uint32_t *cpu) {
    if (gpu) *gpu = d ? d->gpu_draws : 0;
    if (cpu) *cpu = d ? d->cpu_draws : 0;
}

#define E(n) { #n, (void *)n }
const w32_export_t d3d11_exports[] = {
    E(D3D11CreateDevice), E(D3D11CreateDeviceAndSwapChain),
    E(WRLDGetD3D11Backend), E(WRLDGetD3D11DrawStats),
};
const int d3d11_count = ARRAY_LEN(d3d11_exports);

/* WoW64: the signatures of this file's API functions (tools/gen_wow_sigs.py) */
#if defined(__x86_64__) && !defined(WOW_SCAN) && __has_include("d3d11.sig.inc")
#include "d3d11.sig.inc"
#endif
