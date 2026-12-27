/* VirtIO GPU display accelerator: host GPU scanout for QEMU/KVM, plus the
 * control-plane primitives used by the optional virgl 3D backend.
 *
 * The display surface is a 2D resource backed by a contiguous system-RAM
 * buffer (the kernel heap is identity-mapped, so its virtual address is its
 * DMA address). Rendering remains in RAM on the CPU unless VIRTIO_GPU_F_VIRGL
 * is advertised and gpu3d_virgl.c submits virgl 3D commands; the host GPU
 * takes over scanout and compositing. Each damaged rectangle is uploaded with
 * TRANSFER_TO_HOST_2D and made visible with RESOURCE_FLUSH. Resolution changes
 * recreate the resource and scanout. If the control queue fails, the display
 * falls back to the existing boot framebuffer/basic-presenter path. */
#include "kernel.h"
#include "devmgr.h"
#include "virtio.h"
#include "virtgpu.h"

enum {
    CMD_GET_DISPLAY_INFO = 0x0100, CMD_RESOURCE_CREATE_2D = 0x0101, CMD_RESOURCE_UNREF = 0x0102,
    CMD_SET_SCANOUT = 0x0103, CMD_RESOURCE_FLUSH = 0x0104, CMD_TRANSFER_TO_HOST_2D = 0x0105,
    CMD_RESOURCE_ATTACH_BACKING = 0x0106, CMD_RESOURCE_DETACH_BACKING = 0x0107,
    CMD_CTX_CREATE = 0x0200, CMD_CTX_DESTROY = 0x0201, CMD_CTX_ATTACH_RESOURCE = 0x0202,
    CMD_CTX_DETACH_RESOURCE = 0x0203, CMD_RESOURCE_CREATE_3D = 0x0204,
    CMD_TRANSFER_TO_HOST_3D = 0x0205, CMD_TRANSFER_FROM_HOST_3D = 0x0206, CMD_SUBMIT_3D = 0x0207,
    RESP_OK_NODATA = 0x1100, RESP_OK_DISPLAY_INFO = 0x1101,
    FORMAT_B8G8R8A8_UNORM = 1, VIRGL_CTX_ID = 1,
};
typedef struct { uint32_t type, flags; uint64_t fence_id; uint32_t ctx_id, padding; } vg_hdr_t;
typedef struct { int32_t x, y; uint32_t width, height; } vg_rect_t;
typedef struct { vg_rect_t r; uint32_t enabled, flags; } vg_display_t;
typedef struct { vg_hdr_t hdr; vg_display_t display[16]; } vg_display_info_t;
typedef struct { vg_hdr_t hdr; uint32_t resource_id, format, width, height; } vg_create_2d_t;
typedef struct { uint64_t addr; uint32_t length, padding; } vg_mem_entry_t;
typedef struct { vg_hdr_t hdr; uint32_t resource_id, nr_entries; vg_mem_entry_t entry; } vg_attach_t;
typedef struct { vg_hdr_t hdr; vg_rect_t r; uint32_t scanout_id, resource_id; } vg_scanout_t;
typedef struct { vg_hdr_t hdr; vg_rect_t r; uint64_t offset; uint32_t resource_id, padding; } vg_transfer_t;
typedef struct { vg_hdr_t hdr; vg_rect_t r; uint32_t resource_id, padding; } vg_flush_t;
typedef struct { vg_hdr_t hdr; uint32_t resource_id, padding; } vg_unref_t;
typedef struct { vg_hdr_t hdr; uint32_t resource_id, target, format, bind;
                 uint32_t width, height, depth, array_size, last_level, nr_samples, flags, padding; } vg_create_3d_t;
typedef struct { vg_hdr_t hdr; uint32_t x, y, z, w, h, d; uint64_t offset;
                 uint32_t resource_id, level, stride, layer_stride; } vg_transfer_3d_t;
typedef struct { vg_hdr_t hdr; uint32_t size, padding; } vg_submit_t;
typedef struct { vg_hdr_t hdr; uint32_t resource_id, padding; } vg_ctx_res_t;
typedef struct { vg_hdr_t hdr; uint32_t nlen, context_init; char debug_name[64]; } vg_ctx_create_t;
typedef struct { vg_hdr_t hdr; uint32_t resource_id, nr_entries; vg_mem_entry_t entry; } vg_attach_3d_t;

static struct {
    bool ready, tried;
    bool failed;
    bool has_virgl;
    uint32_t next_resource;
    vdev_t v;
    uint8_t *req, *resp;
    uint8_t *fb;
    uint32_t w, h, pitch, resource_id;
    uint32_t max_w, max_h, vram;
    uint32_t transfers;
} G;

static bool vg_match(const pci_dev_t *p) {
    return p && p->vendor == 0x1AF4 && (p->device == 0x1050 || p->device == 0x1010);
}
bool virtgpu_match(const pci_dev_t *p) { return vg_match(p); }
const driver_t drv_virtgpu = { "virtgpu", "VirtIO GPU 2D display accelerator", DC_DISPLAY, "PCI", vg_match };
DRIVER_REGISTER(drv_virtgpu);

bool virtgpu_available(void) { return G.ready; }
const char *virtgpu_name(void) { return "VirtIO GPU 2D scanout"; }
uint32_t virtgpu_completed_transfers(void) { return G.transfers; }

/* one synchronous control-queue request and response */
static bool vg_cmd(const void *req, uint32_t req_len, void *resp, uint32_t resp_len, uint32_t *rtype) {
    if ((!G.v.common && !G.v.io) || !G.req || !G.resp || req_len > 4096 || resp_len > 4096) return false;
    /* Requests live in a low, page-aligned DMA buffer; callers may pass stack structures. */
    if (req != G.req) memcpy(G.req, req, req_len);
    if (resp != G.resp) memset(resp, 0, resp_len);
    else memset(G.resp, 0, resp_len);
    void *bufs[2] = { G.req, resp };
    uint32_t lens[2] = { req_len, resp_len };
    bool wr_[2] = { false, true };
    /* The control queue and its request/response buffers are shared by the
     * display task and the 3D backend. Keep a whole transaction atomic so a
     * concurrent scanout transfer cannot overwrite the in-flight request. */
    task_preempt_disable();
    bool ok = virtio_vq_run(&G.v, 2, bufs, lens, wr_);
    uint32_t t = ok ? ((vg_hdr_t *)resp)->type : 0;
    task_preempt_enable();
    if (!ok) return false;
    if (rtype) *rtype = t;
    return t != 0;
}
static bool vg_nodata(const void *req, uint32_t len) {
    uint32_t type = 0;
    if (!vg_cmd(req, len, G.resp, sizeof(vg_hdr_t), &type)) return false;
    if (type != RESP_OK_NODATA) {
        klog("virtio-gpu: command %u rejected (response %08x)", ((const vg_hdr_t *)req)->type, type);
        return false;
    }
    return true;
}

static bool vg_transfer(int x, int y, int w, int h) {
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > (int)G.w) w = (int)G.w - x;
    if (y + h > (int)G.h) h = (int)G.h - y;
    if (w <= 0 || h <= 0) return true;
    vg_transfer_t t; memset(&t, 0, sizeof t);
    t.hdr.type = CMD_TRANSFER_TO_HOST_2D;
    t.r.x = x; t.r.y = y; t.r.width = (uint32_t)w; t.r.height = (uint32_t)h;
    t.offset = (uint64_t)(uint32_t)y * G.pitch + (uint64_t)(uint32_t)x * 4;
    t.resource_id = G.resource_id;
    __sync_synchronize();
    return vg_nodata(&t, sizeof t);
}
static bool vg_flush(int x, int y, int w, int h) {
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > (int)G.w) w = (int)G.w - x;
    if (y + h > (int)G.h) h = (int)G.h - y;
    if (w <= 0 || h <= 0) return true;
    vg_flush_t f; memset(&f, 0, sizeof f);
    f.hdr.type = CMD_RESOURCE_FLUSH;
    f.r.x = x; f.r.y = y; f.r.width = (uint32_t)w; f.r.height = (uint32_t)h;
    f.resource_id = G.resource_id;
    return vg_nodata(&f, sizeof f);
}

static bool vg_setup(pci_dev_t *p) {
    if (G.tried) return !G.failed;
    G.tried = true;
    if (!virtgpu_match(p)) { G.failed = true; return false; }
    memset(&G.v, 0, sizeof G.v);
    if (!virtio_transport(p, &G.v)) { klog("virtio-gpu: PCI transport not found"); G.failed = true; return false; }
    uint32_t got = 0;
    if (!virtio_negotiate(&G.v, 1u, &got)) { klog("virtio-gpu: feature negotiation failed"); G.failed = true; return false; }
    G.has_virgl = (got & 1u) != 0;
    if (!virtio_queue_setup(&G.v, &G.v.q, 0, 8)) { klog("virtio-gpu: control queue unavailable"); virtio_set_status(&G.v, 0x80); G.failed = true; return false; }
    G.req = kmalloc_aligned(4096, 4096);
    G.resp = kmalloc_aligned(4096, 4096);
    if (!G.req || !G.resp) { kfree_aligned(G.req); kfree_aligned(G.resp); G.req = G.resp = NULL; G.failed = true; return false; }
    virtio_driver_ok(&G.v);
    G.max_w = 4096; G.max_h = 2160; G.vram = 64u << 20;
    /* Ask for the host's preferred display size; keep the requested modes
     * within the host's first enabled output when one is reported. */
    vg_hdr_t q; memset(&q, 0, sizeof q); q.type = CMD_GET_DISPLAY_INFO;
    uint32_t type = 0;
    if (vg_cmd(&q, sizeof q, G.resp, sizeof(vg_display_info_t), &type) && type == RESP_OK_DISPLAY_INFO) {
        vg_display_info_t *di = (vg_display_info_t *)G.resp;
        for (int i = 0; i < 16; i++) if (di->display[i].enabled && di->display[i].r.width >= 16 && di->display[i].r.height >= 16) {
            uint32_t dw = di->display[i].r.width, dh = di->display[i].r.height;
            if (dw <= 4096 && dh <= 2160) { if (dw > G.max_w) G.max_w = dw; if (dh > G.max_h) G.max_h = dh; }
            break;
        }
    }
    klog("virtio-gpu: %s transport, control queue %u entries, max %ux%u, virgl %s", G.v.modern ? "modern" : "legacy",
         G.v.q.size, G.max_w, G.max_h, G.has_virgl ? "advertised" : "unavailable");
    return true;
}

bool virtgpu_init(pci_dev_t *p, int w, int h, uintptr_t *addr, uint32_t *pitch,
                  uint32_t *max_w, uint32_t *max_h, uint32_t *vram) {
    if (!vg_setup(p)) return false;
    if (!virtgpu_set_mode(w, h, addr, pitch)) { klog("virtio-gpu: initial resource/scanout failed"); return false; }
    if (max_w) *max_w = G.max_w;
    if (max_h) *max_h = G.max_h;
    if (vram) *vram = G.vram;
    G.ready = true;
    return true;
}

bool virtgpu_set_mode(int w, int h, uintptr_t *addr, uint32_t *pitch) {
    if (!G.tried || G.failed || !G.req || !G.resp) return false;
    if (w < 16 || h < 16 || w > (int)G.max_w || h > (int)G.max_h) return false;
    uint32_t bytes = (uint32_t)w * (uint32_t)h * 4;
    if ((uint64_t)bytes > G.vram || bytes > 64u * 1024 * 1024) return false;
    uint8_t *fb = kmalloc_aligned(bytes, 4096);
    if (!fb) { klog("virtio-gpu: no memory for %dx%d framebuffer", w, h); return false; }
    uint32_t rid = virtgpu_alloc_resource_id();
    /* stop the old scanout before releasing its resource */
    if (G.resource_id) {
        vg_scanout_t ss; memset(&ss, 0, sizeof ss); ss.hdr.type = CMD_SET_SCANOUT; ss.scanout_id = 0; ss.resource_id = 0;
        vg_nodata(&ss, sizeof ss);
        vg_unref_t u; memset(&u, 0, sizeof u); u.hdr.type = CMD_RESOURCE_UNREF; u.resource_id = G.resource_id;
        vg_nodata(&u, sizeof u);
        if (G.fb) kfree_aligned(G.fb);
        G.fb = NULL; G.resource_id = 0; G.ready = false;
    }
    vg_create_2d_t c; memset(&c, 0, sizeof c);
    c.hdr.type = CMD_RESOURCE_CREATE_2D; c.resource_id = rid; c.format = FORMAT_B8G8R8A8_UNORM;
    c.width = (uint32_t)w; c.height = (uint32_t)h;
    if (!vg_nodata(&c, sizeof c)) { kfree_aligned(fb); return false; }
    vg_attach_t a; memset(&a, 0, sizeof a);
    a.hdr.type = CMD_RESOURCE_ATTACH_BACKING; a.resource_id = rid; a.nr_entries = 1;
    a.entry.addr = dma_addr(fb); a.entry.length = bytes;
    if (!vg_nodata(&a, sizeof a)) {
        vg_unref_t u; memset(&u, 0, sizeof u); u.hdr.type = CMD_RESOURCE_UNREF; u.resource_id = rid; vg_nodata(&u, sizeof u);
        kfree_aligned(fb); return false;
    }
    G.fb = fb; G.resource_id = rid; G.w = (uint32_t)w; G.h = (uint32_t)h; G.pitch = (uint32_t)w * 4;
    memset(fb, 0, bytes);
    vg_scanout_t ss; memset(&ss, 0, sizeof ss);
    ss.hdr.type = CMD_SET_SCANOUT; ss.r.x = 0; ss.r.y = 0; ss.r.width = (uint32_t)w; ss.r.height = (uint32_t)h;
    ss.scanout_id = 0; ss.resource_id = rid;
    if (!vg_nodata(&ss, sizeof ss)) { G.failed = true; return false; }
    if (!vg_transfer(0, 0, w, h) || !vg_flush(0, 0, w, h)) { G.failed = true; return false; }
    G.ready = true;
    if (addr) *addr = (uintptr_t)fb;
    if (pitch) *pitch = G.pitch;
    klog("virtio-gpu: scanout 0 resource %u, %dx%d, pitch %u (host GPU display)", rid, w, h, G.pitch);
    return true;
}

void virtgpu_update(int x, int y, int w, int h) {
    if (!G.ready || !G.fb || !G.resource_id || w <= 0 || h <= 0) return;
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > (int)G.w) w = (int)G.w - x;
    if (y + h > (int)G.h) h = (int)G.h - y;
    if (w <= 0 || h <= 0) return;
    if (vg_transfer(x, y, w, h) && vg_flush(x, y, w, h)) { G.transfers++; return; }
    if (G.ready) klog("virtio-gpu: transfer/flush failed; retaining CPU framebuffer");
    G.ready = false;
}

void virtgpu_cpu_fallback(void) { G.ready = false; }

/* ---------------- virgl 3D control commands ---------------- */
uint32_t virtgpu_alloc_resource_id(void) {
    task_preempt_disable();
    uint32_t id = ++G.next_resource;
    if (!id) id = ++G.next_resource;
    task_preempt_enable();
    return id;
}
bool virtgpu_virgl_available(void) {
    return G.tried && !G.failed && G.has_virgl && G.v.q.desc && G.req && G.resp;
}
bool virtgpu_virgl_ctx_create(void) {
    vg_ctx_create_t c; memset(&c, 0, sizeof c);
    c.hdr.type = CMD_CTX_CREATE; c.hdr.ctx_id = VIRGL_CTX_ID;
    c.nlen = 0;
    return vg_nodata(&c, sizeof c);
}
bool virtgpu_resource_create_3d(uint32_t res, uint32_t target, uint32_t format, uint32_t bind,
                                uint32_t w, uint32_t h, uint32_t depth, uint32_t flags) {
    vg_create_3d_t c; memset(&c, 0, sizeof c);
    c.hdr.type = CMD_RESOURCE_CREATE_3D; c.hdr.ctx_id = VIRGL_CTX_ID;
    c.resource_id = res; c.target = target; c.format = format; c.bind = bind;
    c.width = w; c.height = h; c.depth = depth; c.array_size = 1; c.last_level = 0;
    c.nr_samples = 0; c.flags = flags;
    return vg_nodata(&c, sizeof c);
}
bool virtgpu_resource_attach_backing(uint32_t res, uint64_t addr, uint32_t len) {
    vg_attach_3d_t a; memset(&a, 0, sizeof a);
    a.hdr.type = CMD_RESOURCE_ATTACH_BACKING; a.hdr.ctx_id = VIRGL_CTX_ID;
    a.resource_id = res; a.nr_entries = 1; a.entry.addr = addr; a.entry.length = len;
    return vg_nodata(&a, sizeof a);
}
static bool vg_ctx_resource(uint32_t type, uint32_t res) {
    vg_ctx_res_t c; memset(&c, 0, sizeof c);
    c.hdr.type = type; c.hdr.ctx_id = VIRGL_CTX_ID; c.resource_id = res;
    return vg_nodata(&c, sizeof c);
}
bool virtgpu_ctx_attach_resource(uint32_t res) { return vg_ctx_resource(CMD_CTX_ATTACH_RESOURCE, res); }
bool virtgpu_ctx_detach_resource(uint32_t res) { return vg_ctx_resource(CMD_CTX_DETACH_RESOURCE, res); }
bool virtgpu_resource_unref(uint32_t res) {
    vg_unref_t u; memset(&u, 0, sizeof u);
    u.hdr.type = CMD_RESOURCE_UNREF; u.resource_id = res;
    return vg_nodata(&u, sizeof u);
}
bool virtgpu_transfer_3d(uint32_t res, bool from_host, uint32_t w, uint32_t h, uint32_t d, uint32_t stride) {
    vg_transfer_3d_t t; memset(&t, 0, sizeof t);
    t.hdr.type = from_host ? CMD_TRANSFER_FROM_HOST_3D : CMD_TRANSFER_TO_HOST_3D;
    t.hdr.ctx_id = VIRGL_CTX_ID;
    t.w = w; t.h = h; t.d = d; t.resource_id = res; t.stride = stride;
    return vg_nodata(&t, sizeof t);
}
bool virtgpu_submit_3d(const void *buf, uint32_t len) {
    if (!virtgpu_virgl_available() || !buf || !len || (len & 3) || len > 65536) return false;
    memset(G.req, 0, 32);
    vg_submit_t *s = (vg_submit_t *)G.req;
    s->hdr.type = CMD_SUBMIT_3D; s->hdr.ctx_id = VIRGL_CTX_ID; s->size = len;
    memset(G.resp, 0, 4096);
    void *bufs[3] = { G.req, (void *)buf, G.resp };
    uint32_t lens[3] = { 32, len, 4096 };
    bool wr_[3] = { false, false, true };
    task_preempt_disable();
    bool ok = virtio_vq_run(&G.v, 3, bufs, lens, wr_);
    uint32_t t = ok ? ((vg_hdr_t *)G.resp)->type : 0;
    task_preempt_enable();
    if (!ok) return false;
    if (t != RESP_OK_NODATA) {
        klog("virtio-gpu: SUBMIT_3D rejected (response %08x)", t);
        return false;
    }
    return true;
}
