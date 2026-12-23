/* Read-only inventory of non-Intel PCI GPUs.
 *
 * This module never writes PCI config space, BARs or MMIO and never claims a
 * driver, a display mode or 3D acceleration. It records the vendor/device IDs,
 * PCI class and revision byte so the kernel log and diagnostics can name the
 * hardware that the Basic Display fallback is running on. */
#ifndef GPUDETECT_H
#define GPUDETECT_H
#include "kernel.h"

#define GPUDETECT_MAX 32

typedef enum {
    GPUDETECT_KIND_AMD,
    GPUDETECT_KIND_NVIDIA,
    GPUDETECT_KIND_GENERIC,
} gpudetect_kind_t;

typedef struct gpudetect_entry {
    uint16_t vendor, device;
    uint8_t revision;
    uint8_t cls, sub, prog;
    gpudetect_kind_t kind;
    char name[80];
} gpudetect_entry_t;

/* True for AMD/ATI and NVIDIA vendor IDs and for any non-Intel display-class
 * function (class 0x03). Pure matching: no PCI or MMIO access. */
bool gpudetect_match(const pci_dev_t *p);

/* Rebuild the inventory from a PCI device list. Returns the number recorded. */
int gpudetect_probe_all(const pci_dev_t *devs, int n);
int gpudetect_count(void);

/* Name and summary of entry i, or NULL / 0 when i is out of range. The name
 * is descriptive only; it does not imply that a driver supports the device. */
const char *gpudetect_name(int i);
int gpudetect_summary(int i, char *buf, int cap);
const gpudetect_entry_t *gpudetect_entry(int i);

/* Known marketing name for a vendor/device pair, or NULL if not in the table. */
const char *gpudetect_known_name(uint16_t vendor, uint16_t device);
#endif
