/* Host tests for the on-device GPU validation report. All hardware-facing
 * modules are replaced by small stubs; no GPU, VM or kernel is needed. */
#include "kernel.h"
#include "bootinfo.h"
#include "gpuval.h"
#include "gpudetect.h"
#include "intelgpu.h"

int printf(const char *, ...);
int vsnprintf(char *, size_t, const char *, va_list);

bootinfo_t bootinfo;

/* ---- gpudetect stubs ---- */
#define STUB_GPUS 12
static int stub_gpu_count;
static char stub_gpu_summary[STUB_GPUS][128];

int gpudetect_count(void) { return stub_gpu_count; }
int gpudetect_summary(int i, char *buf, int cap) {
    if (!buf || cap <= 0 || i < 0 || i >= stub_gpu_count) return 0;
    return snprintf(buf, (size_t)cap, "%s", stub_gpu_summary[i]);
}

/* ---- intelgpu stubs ---- */
static bool stub_intel_available;
static const char *stub_intel_name = "Intel Skylake GT2";
static const char *stub_intel_status = "probe ok";
static const char *stub_stage_summary = "stage1=pass gtt=off submit=off";
static const char *stub_device_detail = "PCI 00:02.0 8086:1916 BAR0 mapped";
static const char *stub_diag = "Intel GPU: 8086:1916 Intel Skylake GT2 (Gen9)\nIntel status: probe ok\n";

bool intelgpu_available(void) { return stub_intel_available; }
const char *intelgpu_name(void) { return stub_intel_name; }
const char *intelgpu_status(void) { return stub_intel_status; }
const char *intelgpu_stage_summary(void) { return stub_stage_summary; }
const char *intelgpu_device_detail(void) { return stub_device_detail; }
void intelgpu_diagnostics(char *out, size_t cap) {
    if (!out || cap == 0) return;
    snprintf(out, cap, "%s", stub_diag);
}

/* ---- kernel stubs ---- */
static uint32_t stub_ticks = 12345;
uint32_t timer_ticks(void) { return stub_ticks; }

#define MAX_LOG 128
static char logs[MAX_LOG][320];
static int log_calls;

void klog(const char *fmt, ...) {
    if (log_calls >= MAX_LOG) return;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(logs[log_calls], sizeof logs[log_calls], fmt, ap);
    va_end(ap);
    log_calls++;
}

static int checks, failures;
static void check(const char *name, bool good) {
    checks++;
    if (!good) { printf("FAIL %s\n", name); failures++; }
}

static bool has(const char *hay, const char *needle) {
    return strstr(hay, needle) != NULL;
}

int main(void) {
    /* Option token matching. */
    bootinfo.cmdline = NULL;
    check("absent cmdline is not requested", !gpuval_requested());
    bootinfo.cmdline = "";
    check("empty cmdline is not requested", !gpuval_requested());
    bootinfo.cmdline = "gpuval";
    check("bare gpuval token", gpuval_requested());
    bootinfo.cmdline = "gpuval=1";
    check("gpuval=1 token", gpuval_requested());
    bootinfo.cmdline = "quiet gpuval=1 splash";
    check("gpuval=1 among tokens", gpuval_requested());
    bootinfo.cmdline = "gpuvalx";
    check("gpuvalx rejected", !gpuval_requested());
    bootinfo.cmdline = "gpuval=10";
    check("gpuval=10 rejected", !gpuval_requested());
    bootinfo.cmdline = "gpuval=0";
    check("gpuval=0 rejected", !gpuval_requested());
    bootinfo.cmdline = "nogpuval";
    check("nogpuval rejected", !gpuval_requested());
    bootinfo.cmdline = "quiet\tgpuval=1\tsplash";
    check("tab-separated gpuval token", gpuval_requested());

    /* Full report content. */
    bootinfo.cmdline = "quiet gpuval=1";
    stub_intel_available = true;
    stub_gpu_count = 12;
    for (int i = 0; i < STUB_GPUS; i++)
        snprintf(stub_gpu_summary[i], sizeof stub_gpu_summary[i],
                 "GPU-%02d 1002:%04x class 0300 rev 0x0c", i, 0x6700 + i);

    static char report[4096];
    gpuval_build_report(report, sizeof report);
    check("header", has(report, "THE WRLD OS GPU validation report (read-only)"));
    check("timestamp", has(report, "Generated: 12345 ms since boot"));
    check("cmdline echoed", has(report, "Kernel cmdline: quiet gpuval=1"));
    check("intel name", has(report, "Intel Skylake GT2"));
    check("intel status", has(report, "Intel status: probe ok"));
    check("intel stages", has(report, "Intel stages: stage1=pass gtt=off submit=off"));
    check("intel detail", has(report, "Intel detail: PCI 00:02.0 8086:1916 BAR0 mapped"));
    check("diagnostics included", has(report, "Intel GPU: 8086:1916 Intel Skylake GT2 (Gen9)"));
    check("inventory entry 0", has(report, "GPU-00"));
    check("inventory entry 7", has(report, "GPU-07"));
    check("inventory capped at 8", !has(report, "GPU-08"));
    check("inventory overflow noted", has(report, "4 more not shown"));
    check("disclaimer statement", has(report,
        "No GPU hardware validation is implied; use docs/PHYSICAL_GPU_VALIDATION.md for physical Intel testing."));
    check("report fits and terminated", report[sizeof report - 1] == '\0' && strlen(report) < sizeof report);

    /* Empty inventory and unavailable Intel. */
    stub_intel_available = false;
    stub_gpu_count = 0;
    gpuval_build_report(report, sizeof report);
    check("no GPU inventory says none", has(report, "(none)"));
    check("Intel unavailable noted", has(report, "not available"));
    check("unavailable report keeps disclaimer", has(report, "No GPU hardware validation is implied"));

    /* Bounds safety with tiny caps. */
    char guard[32];
    memset(guard, 0x5A, sizeof guard);
    gpuval_build_report(guard + 1, 1);
    check("cap 1 is empty and NUL", guard[1] == '\0' && (unsigned char)guard[0] == 0x5A);
    memset(guard, 0x5A, sizeof guard);
    gpuval_build_report(guard + 1, 8);
    bool tiny_ok = guard[1] != '\0' && guard[8] == '\0';
    for (int i = 0; i < 9; i++) (void)guard[i];
    check("cap 8 truncates safely", tiny_ok);
    for (int i = 9; i < 32; i++) if ((unsigned char)guard[i] != 0x5A) tiny_ok = false;
    check("cap 8 does not overwrite past end", tiny_ok);
    memset(guard, 0x5A, sizeof guard);
    gpuval_build_report(guard + 2, 20);
    check("cap 20 NUL within bounds", guard[21] == '\0' && (unsigned char)guard[22] == 0x5A);
    gpuval_build_report(NULL, 100);
    gpuval_build_report(guard, 0);
    check("NULL/zero cap ignored", (unsigned char)guard[0] == 0x5A);

    /* Log prefix and bounded lines. */
    stub_intel_available = true;
    stub_gpu_count = 3;
    log_calls = 0;
    gpuval_log_report();
    bool prefix_ok = log_calls > 0 && log_calls <= 65;
    for (int i = 0; i < log_calls; i++)
        if (strncmp(logs[i], "gpuval: ", 8) != 0) prefix_ok = false;
    check("log lines carry gpuval prefix", prefix_ok);
    bool content_logged = false;
    for (int i = 0; i < log_calls; i++)
        if (has(logs[i], "THE WRLD OS GPU validation report")) content_logged = true;
    check("header is logged", content_logged);
    bool disclaim_logged = false;
    for (int i = 0; i < log_calls; i++)
        if (has(logs[i], "No GPU hardware validation is implied")) disclaim_logged = true;
    check("disclaimer is logged", disclaim_logged);

    /* Very long cmdline exercises log line truncation. */
    static char longcmd[1200];
    memset(longcmd, 'a', sizeof longcmd - 1);
    longcmd[sizeof longcmd - 1] = '\0';
    bootinfo.cmdline = longcmd;
    stub_intel_available = false;
    log_calls = 0;
    gpuval_log_report();
    bool bounded = log_calls > 0;
    for (int i = 0; i < log_calls; i++)
        if (strlen(logs[i]) >= 280 || strncmp(logs[i], "gpuval: ", 8) != 0) bounded = false;
    check("log lines bounded and prefixed", bounded);

    printf("GPU validation report tests: %s (%d checks)\n", failures ? "FAILED" : "passed", checks);
    return failures ? 1 : 0;
}
