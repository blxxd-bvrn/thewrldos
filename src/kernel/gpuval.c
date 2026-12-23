/* On-device, read-only GPU validation report.
 *
 * Collects the Intel Gen9 bring-up state and the non-Intel PCI inventory into
 * one bounded text report. Nothing here touches hardware or changes driver
 * behaviour; the output is diagnostic only. */
#include "gpuval.h"
#include "bootinfo.h"
#include "gpudetect.h"
#include "intelgpu.h"

#define GPUVAL_REPORT_CAP    3072
#define GPUVAL_MAX_LINES     64
#define GPUVAL_LINE_CAP      256
#define GPUVAL_MAX_INVENTORY 8

typedef struct {
    char *buf;
    size_t cap;
    size_t len;
    bool full;
} gpuval_buf_t;

static void gpuval_appendf(gpuval_buf_t *b, const char *fmt, ...) {
    if (!b->buf || b->cap == 0) return;
    if (b->full || b->len >= b->cap - 1) {
        b->full = true;
        b->buf[b->cap - 1] = '\0';
        return;
    }
    size_t rem = b->cap - 1 - b->len;    /* leave room for the NUL */
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(b->buf + b->len, rem + 1, fmt, ap);
    va_end(ap);
    if (n < 0) {
        b->buf[b->len] = '\0';
        return;
    }
    if ((size_t)n > rem) {
        b->len = b->cap - 1;
        b->buf[b->len] = '\0';
        b->full = true;
    } else {
        b->len += (size_t)n;
    }
}

static const char *gpuval_text(const char *s) {
    return s && s[0] ? s : "(none)";
}

static bool gpuval_ws(char c) {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

bool gpuval_requested(void) {
    const char *p = bootinfo.cmdline;
    if (!p) return false;
    while (*p) {
        while (*p && gpuval_ws(*p)) p++;
        const char *start = p;
        while (*p && !gpuval_ws(*p)) p++;
        size_t n = (size_t)(p - start);
        if ((n == 6 && !strncmp(start, "gpuval", 6)) ||
            (n == 8 && !strncmp(start, "gpuval=1", 8)))
            return true;
    }
    return false;
}

void gpuval_build_report(char *out, size_t cap) {
    if (!out || cap == 0) return;
    out[0] = '\0';
    gpuval_buf_t b = { out, cap, 0, false };

    gpuval_appendf(&b, "THE WRLD OS GPU validation report (read-only)\n");
    gpuval_appendf(&b, "Generated: %u ms since boot\n", (unsigned)timer_ticks());
    gpuval_appendf(&b, "Kernel cmdline: %s\n", gpuval_text(bootinfo.cmdline));
    gpuval_appendf(&b, "\n");

    gpuval_appendf(&b, "Intel GPU: %s [%s]\n", gpuval_text(intelgpu_name()),
                   intelgpu_available() ? "available" : "not available");
    gpuval_appendf(&b, "Intel status: %s\n", gpuval_text(intelgpu_status()));
    gpuval_appendf(&b, "Intel stages: %s\n", gpuval_text(intelgpu_stage_summary()));
    gpuval_appendf(&b, "Intel detail: %s\n", gpuval_text(intelgpu_device_detail()));
    gpuval_appendf(&b, "\n");

    gpuval_appendf(&b, "Non-Intel GPU inventory (read-only, up to %d entries):\n",
                   GPUVAL_MAX_INVENTORY);
    int gpus = gpudetect_count();
    if (gpus <= 0) {
        gpuval_appendf(&b, "  (none)\n");
    } else {
        int shown = gpus < GPUVAL_MAX_INVENTORY ? gpus : GPUVAL_MAX_INVENTORY;
        for (int i = 0; i < shown; i++) {
            char line[192];
            if (gpudetect_summary(i, line, (int)sizeof line) > 0)
                gpuval_appendf(&b, "  [%d] %s\n", i, line);
        }
        if (gpus > shown)
            gpuval_appendf(&b, "  ... %d more not shown\n", gpus - shown);
    }
    gpuval_appendf(&b, "\n");

    gpuval_appendf(&b, "Intel diagnostics:\n");
    if (intelgpu_available()) {
        char diag[768];
        diag[0] = '\0';
        intelgpu_diagnostics(diag, sizeof diag);
        if (diag[0]) {
            size_t dlen = strlen(diag);
            gpuval_appendf(&b, "%s", diag);
            if (dlen && diag[dlen - 1] != '\n') gpuval_appendf(&b, "\n");
        } else {
            gpuval_appendf(&b, "(none)\n");
        }
    } else {
        gpuval_appendf(&b, "(Intel GPU not available)\n");
    }
    gpuval_appendf(&b, "\n");
    gpuval_appendf(&b, "No GPU hardware validation is implied; use docs/PHYSICAL_GPU_VALIDATION.md for physical Intel testing.\n");
}

void gpuval_log_report(void) {
    char report[GPUVAL_REPORT_CAP];
    gpuval_build_report(report, sizeof report);

    const char *p = report;
    int lines = 0;
    while (*p && lines < GPUVAL_MAX_LINES) {
        const char *e = p;
        while (*e && *e != '\n') e++;
        size_t len = (size_t)(e - p);
        if (len > 0) {
            if (len >= GPUVAL_LINE_CAP) len = GPUVAL_LINE_CAP - 1;
            char line[GPUVAL_LINE_CAP];
            memcpy(line, p, len);
            line[len] = '\0';
            klog("gpuval: %s", line);
            lines++;
        }
        if (!*e) break;
        p = e + 1;
    }
    if (*p && lines >= GPUVAL_MAX_LINES)
        klog("gpuval: ... report truncated after %d lines", lines);
}
