/* Read-only non-Intel GPU inventory. Only PCI config read 0x08 is used to
 * obtain the revision byte; no config writes, BAR mapping or MMIO access. */
#include "gpudetect.h"

#define PCI_VENDOR_AMD     0x1002u
#define PCI_VENDOR_NVIDIA  0x10DEu
#define PCI_VENDOR_INTEL   0x8086u
#define PCI_CLASS_DISPLAY  0x03u
#define PCI_CFG_REVISION   0x08u

typedef struct {
    uint16_t vendor, device;
    const char *name;
} known_gpu_t;

/* Common families only; an unknown ID falls back to a vendor/ID description. */
static const known_gpu_t known_gpus[] = {
    /* AMD / ATI */
    { PCI_VENDOR_AMD, 0x67DF, "AMD Radeon RX 470/480/570/580" },
    { PCI_VENDOR_AMD, 0x683F, "AMD Radeon HD 7700 series" },
    { PCI_VENDOR_AMD, 0x731F, "AMD Radeon RX 5700 series" },
    { PCI_VENDOR_AMD, 0x73BF, "AMD Radeon RX 6800/6900 series" },
    { PCI_VENDOR_AMD, 0x744C, "AMD Radeon RX 7900 series" },
    { PCI_VENDOR_AMD, 0x7550, "AMD Radeon RX 7600 series" },
    /* NVIDIA */
    { PCI_VENDOR_NVIDIA, 0x1B81, "NVIDIA GeForce GTX 1070/1080" },
    { PCI_VENDOR_NVIDIA, 0x1C03, "NVIDIA GeForce GTX 1060" },
    { PCI_VENDOR_NVIDIA, 0x2204, "NVIDIA GeForce RTX 3090" },
    { PCI_VENDOR_NVIDIA, 0x2504, "NVIDIA GeForce RTX 3060" },
    { PCI_VENDOR_NVIDIA, 0x2684, "NVIDIA GeForce RTX 4090" },
    { PCI_VENDOR_NVIDIA, 0x2704, "NVIDIA GeForce RTX 4080" },
};

static gpudetect_entry_t entries[GPUDETECT_MAX];
static int nentries;

const char *gpudetect_known_name(uint16_t vendor, uint16_t device) {
    for (unsigned i = 0; i < ARRAY_LEN(known_gpus); i++)
        if (known_gpus[i].vendor == vendor && known_gpus[i].device == device)
            return known_gpus[i].name;
    return NULL;
}

bool gpudetect_match(const pci_dev_t *p) {
    if (!p) return false;
    if (p->vendor == PCI_VENDOR_INTEL) return false;    /* Intel has its own module */
    if (p->vendor == PCI_VENDOR_AMD || p->vendor == PCI_VENDOR_NVIDIA) return true;
    return p->cls == PCI_CLASS_DISPLAY;
}

int gpudetect_probe_all(const pci_dev_t *devs, int n) {
    nentries = 0;
    if (!devs || n <= 0) return 0;
    for (int i = 0; i < n && nentries < GPUDETECT_MAX; i++) {
        const pci_dev_t *p = &devs[i];
        if (!gpudetect_match(p)) continue;
        gpudetect_entry_t *e = &entries[nentries];
        e->vendor = p->vendor;
        e->device = p->device;
        e->cls = p->cls;
        e->sub = p->sub;
        e->prog = p->prog;
        e->revision = (uint8_t)(pci_cfg_read(p->bus, p->dev, p->fn, PCI_CFG_REVISION) & 0xFFu);
        e->kind = p->vendor == PCI_VENDOR_AMD ? GPUDETECT_KIND_AMD :
                  p->vendor == PCI_VENDOR_NVIDIA ? GPUDETECT_KIND_NVIDIA : GPUDETECT_KIND_GENERIC;
        const char *known = gpudetect_known_name(p->vendor, p->device);
        if (known) snprintf(e->name, sizeof e->name, "%s", known);
        else if (e->kind == GPUDETECT_KIND_AMD)
            snprintf(e->name, sizeof e->name, "AMD/ATI device 0x%04x", p->device);
        else if (e->kind == GPUDETECT_KIND_NVIDIA)
            snprintf(e->name, sizeof e->name, "NVIDIA device 0x%04x", p->device);
        else
            snprintf(e->name, sizeof e->name, "Generic display device %04x:%04x",
                     p->vendor, p->device);
        nentries++;
    }
    return nentries;
}

int gpudetect_count(void) { return nentries; }

const gpudetect_entry_t *gpudetect_entry(int i) {
    return i >= 0 && i < nentries ? &entries[i] : NULL;
}

const char *gpudetect_name(int i) {
    const gpudetect_entry_t *e = gpudetect_entry(i);
    return e ? e->name : NULL;
}

int gpudetect_summary(int i, char *buf, int cap) {
    const gpudetect_entry_t *e = gpudetect_entry(i);
    if (!e || !buf || cap <= 0) return 0;
    int n = snprintf(buf, (size_t)cap,
        "%s [%04x:%04x class %02x%02x rev 0x%02x] (read-only inventory; no driver, no modeset, no 3D)",
        e->name, e->vendor, e->device, e->cls, e->sub, e->revision);
    return n > 0 ? n : 0;
}
