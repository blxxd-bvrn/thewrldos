/* Host tests for the read-only non-Intel GPU inventory. */
#include "kernel.h"
#include "gpudetect.h"

int printf(const char *, ...);

static int checks, failures;
static void check(const char *name, bool good) {
    checks++;
    if (!good) { printf("FAIL %s\n", name); failures++; }
}

static int cfg_reads;
static uint8_t cfg_bad_offset = 0xFF;
static uint8_t cfg_revision;
uint32_t pci_cfg_read(uint8_t bus, uint8_t dev, uint8_t fn, uint8_t off) {
    (void)bus; (void)fn;
    cfg_reads++;
    if (off == 0x08) return cfg_revision;
    cfg_bad_offset = off;
    (void)dev;
    return 0;
}

static pci_dev_t mk(uint8_t dev, uint16_t vendor, uint16_t device, uint8_t cls, uint8_t sub) {
    pci_dev_t p;
    memset(&p, 0, sizeof p);
    p.bus = 0; p.dev = dev; p.fn = 0;
    p.vendor = vendor; p.device = device; p.cls = cls; p.sub = sub; p.prog = 0;
    return p;
}

int main(void) {
    pci_dev_t devs[8];
    memset(devs, 0, sizeof devs);
    devs[0] = mk(1, 0x1002, 0x67DF, 0x03, 0x00);   /* known AMD VGA */
    devs[1] = mk(2, 0x10DE, 0x1C03, 0x03, 0x00);   /* known NVIDIA VGA */
    devs[2] = mk(3, 0x1A03, 0x2000, 0x03, 0x00);   /* generic display class */
    devs[3] = mk(4, 0x1002, 0x1234, 0x03, 0x00);   /* unknown AMD device */
    devs[4] = mk(5, 0x8086, 0x1916, 0x03, 0x00);   /* Intel display: excluded */
    devs[5] = mk(6, 0x8086, 0x15B8, 0x02, 0x00);   /* non-display Intel */
    devs[6] = mk(7, 0x1234, 0x5678, 0x04, 0x00);   /* unknown non-display */
    devs[7] = mk(8, 0x10DE, 0x2204, 0x03, 0x00);   /* known NVIDIA */

    check("match AMD vendor", gpudetect_match(&devs[0]));
    check("match NVIDIA vendor", gpudetect_match(&devs[1]));
    check("match generic display class", gpudetect_match(&devs[2]));
    check("reject Intel display", !gpudetect_match(&devs[4]));
    check("reject non-display unknown vendor", !gpudetect_match(&devs[6]));
    check("reject NULL", !gpudetect_match(NULL));

    cfg_revision = 0x0C;
    int n = gpudetect_probe_all(devs, 8);
    check("probe records five non-Intel GPUs", n == 5 && gpudetect_count() == 5);
    check("revision read only from config 0x08", cfg_reads == 5 && cfg_bad_offset == 0xFF);
    check("off-range name is NULL", gpudetect_name(-1) == NULL && gpudetect_name(5) == NULL);
    check("off-range entry is NULL", gpudetect_entry(-1) == NULL && gpudetect_entry(5) == NULL);
    check("known AMD name", gpudetect_known_name(0x1002, 0x67DF) != NULL &&
          strstr(gpudetect_known_name(0x1002, 0x67DF), "AMD"));
    check("known NVIDIA name", gpudetect_known_name(0x10DE, 0x1C03) != NULL &&
          strstr(gpudetect_known_name(0x10DE, 0x1C03), "NVIDIA"));
    check("unknown name is NULL", gpudetect_known_name(0x1A03, 0x2000) == NULL);
    check("entry 0 name", strstr(gpudetect_name(0), "AMD") != NULL);
    check("entry 1 name", strstr(gpudetect_name(1), "NVIDIA") != NULL);
    check("generic display name", strstr(gpudetect_name(2), "Generic display") != NULL &&
          strstr(gpudetect_name(2), "1a03:2000") != NULL);
    check("unknown AMD fallback name", strstr(gpudetect_name(3), "0x1234") != NULL);

    char s[256];
    int len = gpudetect_summary(0, s, sizeof s);
    check("summary writes text", len > 0 && (size_t)len >= strlen("AMD"));
    check("summary names vendor and device", strstr(s, "1002:67df") != NULL);
    check("summary names class", strstr(s, "class 0300") != NULL);
    check("summary names revision", strstr(s, "rev 0x0c") != NULL);
    check("summary is read-only", strstr(s, "read-only inventory") != NULL);
    check("summary disclaims driver and acceleration",
          strstr(s, "no driver") != NULL && strstr(s, "no modeset") != NULL &&
          strstr(s, "no 3D") != NULL);
    check("summary does not claim active acceleration",
          strstr(s, "modeset active") == NULL && strstr(s, "3D ready") == NULL &&
          strstr(s, "driver loaded") == NULL && strstr(s, "supported") == NULL);
    check("summary off-range returns 0", gpudetect_summary(5, s, sizeof s) == 0);
    check("summary null buffer returns 0", gpudetect_summary(0, NULL, 32) == 0);
    check("summary zero cap returns 0", gpudetect_summary(0, s, 0) == 0);
    char tiny[8];
    int tlen = gpudetect_summary(0, tiny, sizeof tiny);
    check("summary truncates safely", tlen > 0 && tiny[sizeof tiny - 1] == '\0');

    check("empty probe clears count", gpudetect_probe_all(NULL, 0) == 0 && gpudetect_count() == 0);
    check("empty probe name is NULL", gpudetect_name(0) == NULL);

    printf("GPU detect inventory tests: %s (%d checks)\n", failures ? "FAILED" : "passed", checks);
    return failures ? 1 : 0;
}
