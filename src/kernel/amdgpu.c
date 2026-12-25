/* AMD GCN read-only probe core.
 * Explicit table of common GCN1..GCN4 / DCE6..DCE12 display IDs, BAR5 MMIO
 * map and a couple of read-only register reads. This stage never writes MMIO
 * or BARs. Default boot does nothing unless the cmdline requests amdgpu. */
#include "kernel.h"
#include "bootinfo.h"
#include "amdgpu_internal.h"

#define AMD_VENDOR        0x1002u
#define AMD_DISPLAY_CLASS 0x03u

typedef struct {
    uint16_t device;
    const char *name;
    uint8_t gcn;   /* 1..4 */
    uint8_t dce;   /* 6, 8, 10, 11, 12 */
} amd_id_t;

static const amd_id_t amd_ids[] = {
    /* GCN1 / DCE6: Southern Islands */
    { 0x6780, "AMD Radeon HD 7970 (Tahiti)", 1, 6 },
    { 0x6784, "AMD Radeon HD 7970 (Tahiti)", 1, 6 },
    { 0x6788, "AMD Radeon HD 7950 (Tahiti)", 1, 6 },
    { 0x678A, "AMD Radeon HD 7950 (Tahiti)", 1, 6 },
    { 0x6798, "AMD Radeon HD 7970 (Tahiti)", 1, 6 },
    { 0x679A, "AMD Radeon HD 7950 (Tahiti)", 1, 6 },
    { 0x679C, "AMD Radeon HD 7970 (Tahiti)", 1, 6 },
    { 0x679E, "AMD Radeon HD 7970 (Tahiti)", 1, 6 },
    { 0x6790, "AMD Radeon HD 7870 (Pitcairn)", 1, 6 },
    { 0x6791, "AMD Radeon HD 7850 (Pitcairn)", 1, 6 },
    { 0x6792, "AMD Radeon HD 7870 (Pitcairn)", 1, 6 },
    { 0x6810, "AMD Radeon HD 7870 (Pitcairn)", 1, 6 },
    { 0x6811, "AMD Radeon HD 7850 (Pitcairn)", 1, 6 },
    { 0x6816, "AMD Radeon HD 7850 (Pitcairn)", 1, 6 },
    { 0x6817, "AMD Radeon HD 7850 (Pitcairn)", 1, 6 },
    { 0x6818, "AMD Radeon HD 7870 XT (Pitcairn)", 1, 6 },
    { 0x6819, "AMD Radeon HD 7870 XT (Pitcairn)", 1, 6 },
    { 0x6600, "AMD Radeon HD 8570 (Oland)", 1, 6 },
    { 0x6601, "AMD Radeon HD 8570 (Oland)", 1, 6 },
    { 0x6604, "AMD Radeon HD 8570 (Oland)", 1, 6 },
    { 0x6605, "AMD Radeon HD 8570 (Oland)", 1, 6 },
    { 0x6610, "AMD Radeon HD 8570 (Oland)", 1, 6 },
    { 0x6611, "AMD Radeon HD 8570 (Oland)", 1, 6 },
    { 0x6613, "AMD Radeon HD 8570 (Oland)", 1, 6 },
    { 0x6617, "AMD Radeon HD 8570 (Oland)", 1, 6 },
    { 0x6820, "AMD Radeon HD 8730 (Cape Verde)", 1, 6 },
    { 0x6821, "AMD Radeon HD 8770 (Cape Verde)", 1, 6 },
    { 0x6823, "AMD Radeon HD 8570 (Cape Verde)", 1, 6 },
    { 0x6825, "AMD Radeon HD 8570 (Cape Verde)", 1, 6 },
    { 0x6827, "AMD Radeon HD 8570 (Cape Verde)", 1, 6 },
    { 0x6828, "AMD Radeon HD 8570 (Cape Verde)", 1, 6 },
    { 0x6829, "AMD Radeon HD 8570 (Cape Verde)", 1, 6 },
    { 0x682B, "AMD Radeon HD 8570 (Cape Verde)", 1, 6 },
    { 0x682C, "AMD Radeon HD 8570 (Cape Verde)", 1, 6 },
    { 0x682D, "AMD Radeon HD 8570 (Cape Verde)", 1, 6 },
    { 0x682F, "AMD Radeon HD 8570 (Cape Verde)", 1, 6 },
    { 0x6830, "AMD Radeon HD 8570 (Cape Verde)", 1, 6 },
    { 0x6831, "AMD Radeon HD 8570 (Cape Verde)", 1, 6 },
    { 0x6835, "AMD Radeon HD 8570 (Cape Verde)", 1, 6 },
    { 0x6837, "AMD Radeon HD 8570 (Cape Verde)", 1, 6 },
    { 0x6838, "AMD Radeon HD 8570 (Cape Verde)", 1, 6 },
    { 0x6839, "AMD Radeon HD 8570 (Cape Verde)", 1, 6 },
    { 0x683B, "AMD Radeon HD 8570 (Cape Verde)", 1, 6 },
    { 0x683D, "AMD Radeon HD 8570 (Cape Verde)", 1, 6 },
    { 0x683F, "AMD Radeon HD 8570 (Cape Verde)", 1, 6 },
    { 0x6660, "AMD Radeon HD 8550 (Hainan)", 1, 6 },
    { 0x6664, "AMD Radeon HD 8550 (Hainan)", 1, 6 },
    { 0x6665, "AMD Radeon HD 8550 (Hainan)", 1, 6 },
    { 0x6667, "AMD Radeon HD 8550 (Hainan)", 1, 6 },
    { 0x666F, "AMD Radeon HD 8550 (Hainan)", 1, 6 },
    /* GCN2 / DCE8: Sea Islands + Kabini/Kaveri APUs */
    { 0x6640, "AMD Radeon HD 8550 (Bonaire)", 2, 8 },
    { 0x6641, "AMD Radeon HD 8550 (Bonaire)", 2, 8 },
    { 0x6646, "AMD Radeon HD 8550 (Bonaire)", 2, 8 },
    { 0x6647, "AMD Radeon HD 8550 (Bonaire)", 2, 8 },
    { 0x6649, "AMD Radeon HD 8550 (Bonaire)", 2, 8 },
    { 0x6650, "AMD Radeon HD 8550 (Bonaire)", 2, 8 },
    { 0x6651, "AMD Radeon HD 8550 (Bonaire)", 2, 8 },
    { 0x6658, "AMD Radeon HD 8550 (Bonaire)", 2, 8 },
    { 0x665C, "AMD Radeon HD 8550 (Bonaire)", 2, 8 },
    { 0x665D, "AMD Radeon HD 8550 (Bonaire)", 2, 8 },
    { 0x665F, "AMD Radeon HD 8550 (Bonaire)", 2, 8 },
    { 0x67A0, "AMD Radeon R9 290 (Hawaii)", 2, 8 },
    { 0x67A1, "AMD Radeon R9 290 (Hawaii)", 2, 8 },
    { 0x67A2, "AMD Radeon R9 290 (Hawaii)", 2, 8 },
    { 0x67A8, "AMD Radeon R9 290 (Hawaii)", 2, 8 },
    { 0x67A9, "AMD Radeon R9 290 (Hawaii)", 2, 8 },
    { 0x67AA, "AMD Radeon R9 290 (Hawaii)", 2, 8 },
    { 0x67B0, "AMD Radeon R9 290X (Hawaii)", 2, 8 },
    { 0x67B1, "AMD Radeon R9 290X (Hawaii)", 2, 8 },
    { 0x67B8, "AMD Radeon R9 290X (Hawaii)", 2, 8 },
    { 0x67B9, "AMD Radeon R9 290X (Hawaii)", 2, 8 },
    { 0x67BA, "AMD Radeon R9 290X (Hawaii)", 2, 8 },
    { 0x67BE, "AMD Radeon R9 290X (Hawaii)", 2, 8 },
    { 0x9830, "AMD Radeon HD 8400 (Kabini APU)", 2, 8 },
    { 0x9831, "AMD Radeon HD 8400 (Kabini APU)", 2, 8 },
    { 0x9832, "AMD Radeon HD 8400 (Kabini APU)", 2, 8 },
    { 0x9833, "AMD Radeon HD 8400 (Kabini APU)", 2, 8 },
    { 0x9834, "AMD Radeon HD 8400 (Kabini APU)", 2, 8 },
    { 0x9835, "AMD Radeon HD 8400 (Kabini APU)", 2, 8 },
    { 0x9836, "AMD Radeon HD 8400 (Kabini APU)", 2, 8 },
    { 0x9837, "AMD Radeon HD 8400 (Kabini APU)", 2, 8 },
    { 0x9838, "AMD Radeon HD 8400 (Kabini APU)", 2, 8 },
    { 0x9839, "AMD Radeon HD 8400 (Kabini APU)", 2, 8 },
    { 0x983A, "AMD Radeon HD 8400 (Kabini APU)", 2, 8 },
    { 0x983B, "AMD Radeon HD 8400 (Kabini APU)", 2, 8 },
    { 0x983C, "AMD Radeon HD 8400 (Kabini APU)", 2, 8 },
    { 0x983D, "AMD Radeon HD 8400 (Kabini APU)", 2, 8 },
    { 0x983E, "AMD Radeon HD 8400 (Kabini APU)", 2, 8 },
    { 0x983F, "AMD Radeon HD 8400 (Kabini APU)", 2, 8 },
    { 0x1304, "AMD Radeon R7 (Kaveri APU)", 2, 8 },
    { 0x1305, "AMD Radeon R7 (Kaveri APU)", 2, 8 },
    { 0x1306, "AMD Radeon R7 (Kaveri APU)", 2, 8 },
    { 0x1307, "AMD Radeon R7 (Kaveri APU)", 2, 8 },
    { 0x1308, "AMD Radeon R7 (Kaveri APU)", 2, 8 },
    { 0x1309, "AMD Radeon R7 (Kaveri APU)", 2, 8 },
    { 0x130A, "AMD Radeon R7 (Kaveri APU)", 2, 8 },
    { 0x130B, "AMD Radeon R7 (Kaveri APU)", 2, 8 },
    { 0x130C, "AMD Radeon R7 (Kaveri APU)", 2, 8 },
    { 0x130D, "AMD Radeon R7 (Kaveri APU)", 2, 8 },
    { 0x130E, "AMD Radeon R7 (Kaveri APU)", 2, 8 },
    { 0x130F, "AMD Radeon R7 (Kaveri APU)", 2, 8 },
    { 0x1310, "AMD Radeon R7 (Kaveri APU)", 2, 8 },
    { 0x1311, "AMD Radeon R7 (Kaveri APU)", 2, 8 },
    { 0x1312, "AMD Radeon R7 (Kaveri APU)", 2, 8 },
    { 0x1313, "AMD Radeon R7 (Kaveri APU)", 2, 8 },
    { 0x1314, "AMD Radeon R7 (Kaveri APU)", 2, 8 },
    { 0x1315, "AMD Radeon R7 (Kaveri APU)", 2, 8 },
    { 0x1316, "AMD Radeon R7 (Kaveri APU)", 2, 8 },
    { 0x1317, "AMD Radeon R7 (Kaveri APU)", 2, 8 },
    { 0x1318, "AMD Radeon R7 (Kaveri APU)", 2, 8 },
    { 0x1319, "AMD Radeon R7 (Kaveri APU)", 2, 8 },
    { 0x131A, "AMD Radeon R7 (Kaveri APU)", 2, 8 },
    { 0x131B, "AMD Radeon R7 (Kaveri APU)", 2, 8 },
    { 0x131C, "AMD Radeon R7 (Kaveri APU)", 2, 8 },
    { 0x131D, "AMD Radeon R7 (Kaveri APU)", 2, 8 },
    /* GCN3 / DCE10: Tonga, Fiji, Carrizo */
    { 0x6920, "AMD Radeon R9 380 (Tonga)", 3, 10 },
    { 0x6921, "AMD Radeon R9 380 (Tonga)", 3, 10 },
    { 0x6928, "AMD Radeon R9 380X (Tonga)", 3, 10 },
    { 0x6929, "AMD Radeon R9 380X (Tonga)", 3, 10 },
    { 0x692B, "AMD Radeon R9 380X (Tonga)", 3, 10 },
    { 0x692F, "AMD Radeon R9 380X (Tonga)", 3, 10 },
    { 0x6930, "AMD Radeon R9 380 (Tonga)", 3, 10 },
    { 0x6938, "AMD Radeon R9 380 (Tonga)", 3, 10 },
    { 0x6939, "AMD Radeon R9 380 (Tonga)", 3, 10 },
    { 0x7300, "AMD Radeon R9 Fury (Fiji)", 3, 10 },
    { 0x730F, "AMD Radeon R9 Fury (Fiji)", 3, 10 },
    { 0x9870, "AMD Radeon R6 (Carrizo APU)", 3, 10 },
    { 0x9871, "AMD Radeon R6 (Carrizo APU)", 3, 10 },
    { 0x9872, "AMD Radeon R6 (Carrizo APU)", 3, 10 },
    { 0x9873, "AMD Radeon R6 (Carrizo APU)", 3, 10 },
    { 0x9874, "AMD Radeon R6 (Carrizo APU)", 3, 10 },
    { 0x9875, "AMD Radeon R6 (Carrizo APU)", 3, 10 },
    { 0x9876, "AMD Radeon R6 (Carrizo APU)", 3, 10 },
    { 0x9877, "AMD Radeon R6 (Carrizo APU)", 3, 10 },
    /* GCN4 / DCE11: Polaris 10/11/12 */
    { 0x67C0, "AMD Radeon RX 470/480 (Polaris 10)", 4, 11 },
    { 0x67C1, "AMD Radeon RX 470/480 (Polaris 10)", 4, 11 },
    { 0x67C4, "AMD Radeon RX 470/480 (Polaris 10)", 4, 11 },
    { 0x67C7, "AMD Radeon RX 470/480 (Polaris 10)", 4, 11 },
    { 0x67DF, "AMD Radeon RX 470/480/570/580 (Polaris 10)", 4, 11 },
    { 0x67E0, "AMD Radeon RX 460/560 (Polaris 11)", 4, 11 },
    { 0x67E1, "AMD Radeon RX 460/560 (Polaris 11)", 4, 11 },
    { 0x67E3, "AMD Radeon RX 460/560 (Polaris 11)", 4, 11 },
    { 0x67E8, "AMD Radeon RX 460/560 (Polaris 11)", 4, 11 },
    { 0x67EB, "AMD Radeon RX 460/560 (Polaris 11)", 4, 11 },
    { 0x67EF, "AMD Radeon RX 460/560 (Polaris 11)", 4, 11 },
    { 0x67FF, "AMD Radeon RX 460/560 (Polaris 11)", 4, 11 },
    { 0x6980, "AMD Radeon RX 550 (Polaris 12)", 4, 11 },
    { 0x6981, "AMD Radeon RX 550 (Polaris 12)", 4, 11 },
    { 0x6985, "AMD Radeon RX 550 (Polaris 12)", 4, 11 },
    { 0x6986, "AMD Radeon RX 550 (Polaris 12)", 4, 11 },
    { 0x6987, "AMD Radeon RX 550 (Polaris 12)", 4, 11 },
    { 0x699F, "AMD Radeon RX 550 (Polaris 12)", 4, 11 },
    /* GCN4 / DCE12: Vega 10/20 and Raven APUs */
    { 0x6860, "AMD Radeon RX Vega (Vega 10)", 4, 12 },
    { 0x6861, "AMD Radeon RX Vega (Vega 10)", 4, 12 },
    { 0x6862, "AMD Radeon RX Vega (Vega 10)", 4, 12 },
    { 0x6863, "AMD Radeon RX Vega (Vega 10)", 4, 12 },
    { 0x6864, "AMD Radeon RX Vega (Vega 10)", 4, 12 },
    { 0x6867, "AMD Radeon RX Vega (Vega 10)", 4, 12 },
    { 0x6868, "AMD Radeon RX Vega (Vega 10)", 4, 12 },
    { 0x6869, "AMD Radeon RX Vega (Vega 10)", 4, 12 },
    { 0x686A, "AMD Radeon RX Vega (Vega 10)", 4, 12 },
    { 0x686B, "AMD Radeon RX Vega (Vega 10)", 4, 12 },
    { 0x686C, "AMD Radeon RX Vega (Vega 10)", 4, 12 },
    { 0x686D, "AMD Radeon RX Vega (Vega 10)", 4, 12 },
    { 0x686E, "AMD Radeon RX Vega (Vega 10)", 4, 12 },
    { 0x686F, "AMD Radeon RX Vega (Vega 10)", 4, 12 },
    { 0x687F, "AMD Radeon RX Vega 56/64 (Vega 10)", 4, 12 },
    { 0x66A0, "AMD Radeon VII (Vega 20)", 4, 12 },
    { 0x66A1, "AMD Radeon VII (Vega 20)", 4, 12 },
    { 0x66A2, "AMD Radeon VII (Vega 20)", 4, 12 },
    { 0x66A3, "AMD Radeon VII (Vega 20)", 4, 12 },
    { 0x66A7, "AMD Radeon VII (Vega 20)", 4, 12 },
    { 0x66AF, "AMD Radeon VII (Vega 20)", 4, 12 },
    { 0x69A0, "AMD Radeon Pro Vega (Vega 12)", 4, 12 },
    { 0x69A1, "AMD Radeon Pro Vega (Vega 12)", 4, 12 },
    { 0x69A2, "AMD Radeon Pro Vega (Vega 12)", 4, 12 },
    { 0x69A3, "AMD Radeon Pro Vega (Vega 12)", 4, 12 },
    { 0x69AF, "AMD Radeon Pro Vega (Vega 12)", 4, 12 },
    { 0x15DD, "AMD Radeon Vega (Raven Ridge APU)", 4, 12 },
    { 0x15D8, "AMD Radeon Vega (Picasso APU)", 4, 12 },
};

typedef struct {
    bool requested, off, probe, validate, modeset;
    bool mem, gtt, cmd, enable3d;
} amdgpu_opts_t;

static uintptr_t mapped_bar;
static uint64_t bar_phys;
static pci_dev_t probed_pci;
static const amd_id_t *detected;
static bool ready;
static bool did_validate, did_apply;
static amdgpu_opts_t active_opts;
static uint32_t probe_reg0, probe_reg1;
static char name[96] = "AMD GCN GPU";
static char status[256] = "not probed";
static char summary[160] = "not active";

static const amd_id_t *lookup(uint16_t device) {
    for (size_t i = 0; i < ARRAY_LEN(amd_ids); i++)
        if (amd_ids[i].device == device) return &amd_ids[i];
    return NULL;
}

static amdgpu_opts_t parse_options(void) {
    amdgpu_opts_t o;
    memset(&o, 0, sizeof o);
    const char *p = bootinfo.cmdline;
    while (p && *p) {
        while (*p == ' ' || *p == '\t') p++;
        const char *end = p;
        while (*end && *end != ' ' && *end != '\t') end++;
        size_t n = (size_t)(end - p);
        if (n >= 6 && !strncmp(p, "amdgpu", 6)) {
            if (n == 6) { o.requested = true; o.probe = true; o.off = false; }
            else if (p[6] == '=') {
                const char *v = p + 7;
                while (v < end) {
                    const char *c = v;
                    while (c < end && *c != ',') c++;
                    size_t l = (size_t)(c - v);
                    if (l == 3 && !strncmp(v, "off", 3)) {
                        o.off = true; o.requested = false;
                        o.probe = o.validate = o.modeset = o.mem = o.gtt = o.cmd = o.enable3d = false;
                    } else if (l == 5 && !strncmp(v, "probe", 5)) {
                        o.requested = true; o.probe = true; o.off = false;
                    } else if (l == 8 && !strncmp(v, "validate", 8)) {
                        o.requested = true; o.probe = true; o.validate = true; o.off = false;
                    } else if (l == 7 && !strncmp(v, "modeset", 7)) {
                        o.requested = true; o.probe = true; o.modeset = true; o.off = false;
                    } else if (l == 3 && !strncmp(v, "mem", 3)) {
                        o.requested = true; o.probe = true; o.mem = true; o.off = false;
                    } else if (l == 3 && !strncmp(v, "gtt", 3)) {
                        o.requested = true; o.probe = true; o.mem = true; o.gtt = true; o.off = false;
                    } else if ((l == 3 && !strncmp(v, "cmd", 3)) ||
                               (l == 4 && !strncmp(v, "ring", 4))) {
                        o.requested = true; o.probe = true; o.mem = true; o.cmd = true; o.off = false;
                    } else if (l == 2 && !strncmp(v, "3d", 2)) {
                        o.requested = true; o.probe = true; o.mem = true; o.cmd = true;
                        o.enable3d = true; o.off = false;
                    } else if (l == 3 && !strncmp(v, "all", 3)) {
                        o.requested = true; o.probe = true; o.off = false;
                        o.mem = o.gtt = o.cmd = o.validate = true;
                    }
                    v = c < end ? c + 1 : end;
                }
            }
        }
        p = end;
    }
    return o;
}

/* True only when the command line explicitly selects the AMD probe stage.
 * video.c uses this before touching any device so default boot stays inert. */
bool amdgpu_cmdline_requested(void) {
    amdgpu_opts_t o = parse_options();
    return o.requested && !o.off;
}
/* True only when amdgpu=3d explicitly requested the experimental 3D stage. */
bool amdgpu_3d_stage_requested(void) {
    amdgpu_opts_t o = parse_options();
    return o.requested && !o.off && o.enable3d;
}

bool amdgpu_match(const pci_dev_t *p) {
    return p && p->vendor == AMD_VENDOR && p->cls == AMD_DISPLAY_CLASS && lookup(p->device) != NULL;
}

uint32_t amdgpu_mmio_read(uint32_t off) {
    if (!mapped_bar || off > AMDGPU_MMIO_BYTES - 4u) return 0xFFFFFFFFu;
    return *(volatile uint32_t *)(mapped_bar + off);
}

void amdgpu_mmio_write(uint32_t off, uint32_t value) {
    if (!mapped_bar || off > AMDGPU_MMIO_BYTES - 4u) return;
    *(volatile uint32_t *)(mapped_bar + off) = value;
}

uint64_t amdgpu_bar_physical(void) { return bar_phys; }
uintptr_t amdgpu_bar_mapped(void) { return mapped_bar; }
const pci_dev_t *amdgpu_pci(void) { return detected ? &probed_pci : NULL; }

static void set_status(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(status, sizeof status, fmt, ap);
    va_end(ap);
}

bool amdgpu_available(void) { return ready; }
const char *amdgpu_name(void) { return name; }
const char *amdgpu_status(void) { return status; }
int amdgpu_generation(void) { return detected ? detected->gcn : 0; }
int amdgpu_dce_version(void) { return detected ? detected->dce : 0; }
const char *amdgpu_stage_summary(void) { return summary; }

bool amdgpu_probe(const pci_dev_t *p) {
    mapped_bar = 0; bar_phys = 0; detected = NULL; ready = false;
    did_validate = did_apply = false;
    probe_reg0 = probe_reg1 = 0;
    snprintf(name, sizeof name, "AMD GCN GPU");
    snprintf(summary, sizeof summary, "not active");
    active_opts = parse_options();

    if (active_opts.off) { set_status("disabled by amdgpu=off"); return false; }
    if (!active_opts.requested) {
        set_status("not requested; default boot leaves the firmware display untouched (use amdgpu=probe)");
        return false;
    }
    if (!p) { set_status("no PCI device"); return false; }
    if (p->vendor != AMD_VENDOR) { set_status("not an AMD/ATI PCI device"); return false; }
    if (p->cls != AMD_DISPLAY_CLASS) {
        set_status("AMD/ATI %04x:%04x is not a display adapter", p->vendor, p->device);
        return false;
    }
    detected = lookup(p->device);
    if (!detected) {
        set_status("unknown AMD display ID %04x:%04x (not in the GCN/DCE table)", p->vendor, p->device);
        return false;
    }
    probed_pci = *p;
    snprintf(name, sizeof name, "%s", detected->name);

    bool is_io = true;
    uint64_t bar = pci_bar64(p, 5, &is_io);
    if (is_io || !bar || bar + AMDGPU_MMIO_BYTES < bar) {
        set_status("%s: BAR5 is missing or not a memory BAR", name);
        return false;
    }
    bar_phys = bar;
    pci_enable(p, false, true);              /* memory decode only; no I/O, no writes */
    uintptr_t mapped = paging_map_mmio(bar, AMDGPU_MMIO_BYTES);
    if (!mapped) {
        set_status("%s: cannot map BAR5 MMIO at %llx", name, (unsigned long long)bar);
        return false;
    }
    mapped_bar = mapped;

    /* Read-only liveness check: a dead BAR returns all ones. */
    probe_reg0 = amdgpu_mmio_read(0x0000u);
    probe_reg1 = amdgpu_mmio_read(0x0004u);
    if (probe_reg0 == 0xFFFFFFFFu && probe_reg1 == 0xFFFFFFFFu) {
        mapped_bar = 0;
        set_status("%s: BAR5 MMIO did not respond (read 0xFFFFFFFF); read-only probe failed", name);
        return false;
    }

    ready = true;
    set_status("%s: GCN%d/DCE%d read-only MMIO probe OK (BAR5 %llx, regs %08x/%08x); no driver or modeset claimed",
               name, detected->gcn, detected->dce, (unsigned long long)bar, probe_reg0, probe_reg1);
    klog("amdgpu: %04x:%04x %s: GCN%d DCE%d BAR5 %llx mapped %uk, regs %08x/%08x (read-only probe; no MMIO writes)",
         p->vendor, p->device, name, detected->gcn, detected->dce,
         (unsigned long long)bar, AMDGPU_MMIO_BYTES >> 10, probe_reg0, probe_reg1);

    bool did_mem = false, did_gart = false, did_cmd = false;
    if (active_opts.mem) {
        did_mem = amdgpu_mem_probe();
        klog("amdgpu: %s", amdgpu_mem_status());
        if (!did_mem) {
            klog("amdgpu: VRAM stage unavailable; GART/command stages skipped and CPU/Basic Display fallback retained");
        } else if (active_opts.gtt) {
            did_gart = amdgpu_gart_probe();
            klog("amdgpu: %s", amdgpu_gart_status());
        }
        if (did_mem && active_opts.cmd) {
            did_cmd = amdgpu_cmd_probe();
            klog("amdgpu: %s", amdgpu_cmd_status());
        }
    }
    if (active_opts.validate) {
        did_validate = true;
        (void)amdgpu_dce_validate();
        klog("amdgpu: %s", amdgpu_dce_status());
    }
    if (active_opts.modeset) {
        did_apply = true;
        (void)amdgpu_dce_apply();
        klog("amdgpu: %s", amdgpu_dce_status());
    }
    if (did_apply && amdgpu_dce_active()) {
        snprintf(summary, sizeof summary, "MMIO probe + DCE modeset applied%s%s%s (physical validation pending)",
                 did_mem ? " + VRAM" : "", did_gart ? "/GART" : "",
                 did_cmd ? "/PM4 ring" : "");
        set_status("%s: probe OK; DCE modeset requested/applied%s%s%s; physical validation not performed",
                   name, did_mem ? ", VRAM ready" : "", did_gart ? ", GART ready" : "",
                   did_cmd ? ", GFX ring ready" : "");
    } else if (did_validate) {
        snprintf(summary, sizeof summary, "MMIO probe + DCE validation report%s%s%s (read-only for display)",
                 did_mem ? " + VRAM" : "", did_gart ? "/GART" : "",
                 did_cmd ? "/PM4 ring" : "");
        set_status("%s: probe OK; DCE validation report only%s%s%s; physical validation not performed",
                   name, did_mem ? ", VRAM ready" : "", did_gart ? ", GART ready" : "",
                   did_cmd ? ", GFX ring ready" : "");
    } else if (did_mem || did_gart || did_cmd) {
        snprintf(summary, sizeof summary, "MMIO probe%s%s%s; firmware display untouched; physical validation pending",
                 did_mem ? " + VRAM" : "", did_gart ? "/GART" : "",
                 did_cmd ? "/PM4 ring" : "");
        set_status("%s: probe OK%s%s%s; physical validation not performed",
                   name, did_mem ? ", VRAM ready" : "", did_gart ? ", GART ready" : "",
                   did_cmd ? ", GFX ring ready" : "");
    } else if (active_opts.mem || active_opts.gtt || active_opts.cmd) {
        snprintf(summary, sizeof summary, "read-only MMIO probe only; requested memory/command stage unavailable; CPU fallback");
        set_status("%s: read-only probe OK; requested VRAM/GART/command stage unavailable; CPU fallback retained", name);
    } else {
        snprintf(summary, sizeof summary, "read-only MMIO probe only; firmware display untouched");
    }
    if (active_opts.enable3d) {
        size_t su = strlen(summary);
        if (su + 24u < sizeof summary)
            snprintf(summary + su, sizeof summary - su, " + 3D stage requested");
        klog("amdgpu: 3D stage requested (SM3 subset + 2D textures; hardware self-test runs at GPU HAL init; physical validation pending)");
    }
    return true;
}

void amdgpu_diagnostics(char *out, size_t cap) {
    if (!out || !cap) return;
    if (!detected) {
        snprintf(out, cap, "AMD GCN: not probed (%s); read-only probe path; no driver, modeset or physical validation claimed", status);
        return;
    }
    int n = snprintf(out, cap,
        "AMD GCN %04x:%04x %s: generation=GCN%d DCE=%d BAR5 phys=%llx mapped=%llx regs=%08x/%08x; "
        "read-only probe only; %s; physical validation not performed; stages: %s",
        probed_pci.vendor, probed_pci.device, name, detected->gcn, detected->dce,
        (unsigned long long)bar_phys, (unsigned long long)mapped_bar, probe_reg0, probe_reg1,
        status, summary);
    if (n > 0 && (size_t)n < cap && cap - (size_t)n > 1) {
        size_t used = (size_t)n;
        out[used++] = ' ';
        out[used] = 0;
        amdgpu_dce_diagnostics(out + used, cap - used);
    }
    size_t used = strlen(out);
    if (used + 1u < cap) {
        out[used++] = '\n';
        out[used] = 0;
        amdgpu_mem_diagnostics(out + used, cap - used);
    }
    used = strlen(out);
    if (used + 1u < cap) {
        out[used++] = '\n';
        out[used] = 0;
        amdgpu_gart_diagnostics(out + used, cap - used);
    }
    used = strlen(out);
    if (used + 1u < cap) {
        out[used++] = '\n';
        out[used] = 0;
        amdgpu_cmd_diagnostics(out + used, cap - used);
    }
}

const driver_t drv_amdgpu = {
    "amdgpu", "AMD GCN/DCE (read-only probe, opt-in diagnostic stages)", DC_DISPLAY, "PCI", amdgpu_match
};

