/* On-device, read-only GPU validation report.
 *
 * This module only collects the already-recorded Intel bring-up and PCI
 * inventory state into a human-readable report. It never accesses GPU
 * registers, BARs or config space and makes no claim of hardware validation. */
#ifndef GPUVAL_H
#define GPUVAL_H
#include "kernel.h"

/* Build the multiline report into out (always NUL-terminated when cap > 0). */
void gpuval_build_report(char *out, size_t cap);

/* Log the report through klog with a "gpuval: " prefix per line. */
void gpuval_log_report(void);

/* True when bootinfo.cmdline contains the token "gpuval" or "gpuval=1". */
bool gpuval_requested(void);

#endif
