/* VirtIO GPU display accelerator (QEMU/KVM virtio-gpu and virtio-vga).
 * The guest framebuffer is a normal RAM resource attached to the host GPU;
 * damaged regions are transferred and flushed over the control queue, and the
 * host GPU scans out the result. When VIRTIO_GPU_F_VIRGL is advertised the
 * control plane also carries virgl 3D contexts/resources/submissions for
 * src/kernel/gpu3d_virgl.c. */
#ifndef VIRTGPU_H
#define VIRTGPU_H
#include "kernel.h"
#include "devmgr.h"

bool virtgpu_match(const pci_dev_t *p);
bool virtgpu_init(pci_dev_t *p, int w, int h, uintptr_t *addr, uint32_t *pitch,
                  uint32_t *max_w, uint32_t *max_h, uint32_t *vram);
bool virtgpu_set_mode(int w, int h, uintptr_t *addr, uint32_t *pitch);
void virtgpu_update(int x, int y, int w, int h);
void virtgpu_cpu_fallback(void);
bool virtgpu_available(void);
/* Virgl 3D control-plane helpers for src/kernel/gpu3d_virgl.c. */
bool virtgpu_virgl_available(void);
uint32_t virtgpu_alloc_resource_id(void);
bool virtgpu_virgl_ctx_create(void);
bool virtgpu_resource_create_3d(uint32_t res, uint32_t target, uint32_t format, uint32_t bind,
                                uint32_t w, uint32_t h, uint32_t depth, uint32_t flags);
bool virtgpu_resource_attach_backing(uint32_t res, uint64_t addr, uint32_t len);
bool virtgpu_ctx_attach_resource(uint32_t res);
bool virtgpu_ctx_detach_resource(uint32_t res);
bool virtgpu_resource_unref(uint32_t res);
bool virtgpu_transfer_3d(uint32_t res, bool from_host, uint32_t w, uint32_t h, uint32_t d, uint32_t stride);
bool virtgpu_submit_3d(const void *buf, uint32_t len);
const char *virtgpu_name(void);
uint32_t virtgpu_completed_transfers(void);
extern const driver_t drv_virtgpu;
#endif
