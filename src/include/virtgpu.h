/* VirtIO GPU 2D display accelerator (QEMU/KVM virtio-gpu and virtio-vga).
 * The guest framebuffer is a normal RAM resource attached to the host GPU;
 * damaged regions are transferred and flushed over the control queue, and the
 * host GPU scans out the result. No virgl/3D command stream is used. */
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
const char *virtgpu_name(void);
uint32_t virtgpu_completed_transfers(void);
extern const driver_t drv_virtgpu;
#endif
