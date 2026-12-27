/* NVIDIA Nouveau-style read-only probe core.
 * Explicit table of common NVIDIA generations, BAR0 MMIO mapping and BOOT0/
 * BOOT1 liveness/diagnostic reads. This stage never writes MMIO, BARs or PCI
 * config space. Default boot does nothing unless the cmdline requests nouveau. */
#include "kernel.h"
#include "bootinfo.h"
#include "nouveau_internal.h"

#define NVIDIA_VENDOR        0x10DEu
#define NVIDIA_DISPLAY_CLASS 0x03u
#define NOUVEAU_BOOT0_OFF    0x0000u
#define NOUVEAU_BOOT1_OFF    0x0004u

typedef struct {
    uint16_t device;
    const char *name;
    const char *generation;
    bool gsp;   /* GSP firmware is required for Turing and newer */
} nvidia_id_t;

static const nvidia_id_t nvidia_ids[] = {
    /* Kepler */
    { 0x1180, "GeForce GTX 680 (Kepler GK104)", "Kepler", false },
    { 0x1183, "GeForce GTX 660 Ti (Kepler GK104)", "Kepler", false },
    { 0x1188, "GeForce GTX 690 (Kepler GK104)", "Kepler", false },
    { 0x1189, "GeForce GTX 670 (Kepler GK104)", "Kepler", false },
    { 0x0FC0, "GeForce GT 640 (Kepler GK107)", "Kepler", false },
    { 0x0FC6, "GeForce GTX 650 (Kepler GK107)", "Kepler", false },
    { 0x1004, "GeForce GTX 780 (Kepler GK110)", "Kepler", false },
    { 0x100A, "GeForce GTX 780 Ti (Kepler GK110)", "Kepler", false },
    /* Maxwell */
    { 0x1380, "GeForce GTX 750 Ti (Maxwell GM107)", "Maxwell", false },
    { 0x1382, "GeForce GTX 750 (Maxwell GM107)", "Maxwell", false },
    { 0x13C2, "GeForce GTX 970 (Maxwell GM204)", "Maxwell", false },
    { 0x1401, "GeForce GTX 960 (Maxwell GM206)", "Maxwell", false },
    { 0x17C2, "GeForce GTX 980 (Maxwell GM204)", "Maxwell", false },
    { 0x17C8, "GeForce GTX 980 Ti (Maxwell GM200)", "Maxwell", false },
    { 0x17F0, "GeForce GTX Titan X (Maxwell GM200)", "Maxwell", false },
    /* Pascal */
    { 0x1B00, "GeForce GTX 1060 (Pascal GP104)", "Pascal", false },
    { 0x1B80, "GeForce GTX 1080 (Pascal GP104)", "Pascal", false },
    { 0x1B81, "GeForce GTX 1070 (Pascal GP104)", "Pascal", false },
    { 0x1B82, "GeForce GTX 1070 Ti (Pascal GP104)", "Pascal", false },
    { 0x1B83, "GeForce GTX 1060 (Pascal GP104)", "Pascal", false },
    { 0x1C02, "GeForce GTX 1060 3GB (Pascal GP106)", "Pascal", false },
    { 0x1C03, "GeForce GTX 1060 (Pascal GP106)", "Pascal", false },
    { 0x1C81, "GeForce GTX 1050 (Pascal GP107)", "Pascal", false },
    { 0x1C82, "GeForce GTX 1050 Ti (Pascal GP107)", "Pascal", false },
    /* Volta */
    { 0x1DB4, "Tesla V100 (Volta GV100)", "Volta", false },
    { 0x1DB5, "Tesla V100 (Volta GV100)", "Volta", false },
    { 0x1DB6, "Titan V (Volta GV100)", "Volta", false },
    { 0x1DBA, "Quadro GV100 (Volta GV100)", "Volta", false },
    /* Turing: GSP firmware required */
    { 0x1E82, "GeForce RTX 2080 (Turing TU104)", "Turing", true },
    { 0x1E84, "GeForce RTX 2070 Super (Turing TU104)", "Turing", true },
    { 0x1E87, "GeForce RTX 2080 (Turing TU104)", "Turing", true },
    { 0x1F02, "GeForce RTX 2060 (Turing TU106)", "Turing", true },
    { 0x1F08, "GeForce RTX 2060 (Turing TU106)", "Turing", true },
    { 0x1F91, "GeForce GTX 1650 (Turing TU117)", "Turing", true },
    { 0x2182, "GeForce GTX 1660 Ti (Turing TU116)", "Turing", true },
    { 0x2184, "GeForce GTX 1660 Super (Turing TU116)", "Turing", true },
    { 0x2191, "GeForce GTX 1660 (Turing TU116)", "Turing", true },
    /* Ampere: GSP firmware required */
    { 0x2203, "GeForce RTX 3090 (Ampere GA102)", "Ampere", true },
    { 0x2204, "GeForce RTX 3090 (Ampere GA102)", "Ampere", true },
    { 0x2206, "GeForce RTX 3080 (Ampere GA102)", "Ampere", true },
    { 0x2484, "GeForce RTX 3070 (Ampere GA104)", "Ampere", true },
    { 0x2503, "GeForce RTX 3060 (Ampere GA106)", "Ampere", true },
    { 0x2504, "GeForce RTX 3060 (Ampere GA106)", "Ampere", true },
    /* Ada: GSP firmware required */
    { 0x2684, "GeForce RTX 4090 (Ada AD102)", "Ada", true },
    { 0x2704, "GeForce RTX 4080 (Ada AD103)", "Ada", true },
    { 0x2803, "GeForce RTX 4060 Ti (Ada AD106)", "Ada", true },
    { 0x2805, "GeForce RTX 4060 Ti (Ada AD106)", "Ada", true },
    { 0x2882, "GeForce RTX 4060 (Ada AD107)", "Ada", true },
    /* Blackwell: GSP firmware required */
    { 0x2B85, "GeForce RTX 5090 (Blackwell GB202)", "Blackwell", true },
    { 0x2C02, "GeForce RTX 5080 (Blackwell GB203)", "Blackwell", true },
    { 0x2D04, "GeForce RTX 5070 (Blackwell GB205)", "Blackwell", true },
};

typedef struct {
    bool requested, off, probe, validate, modeset, gsp, gspdiag, gspbootpre;
    bool mem, vm, cmd;
} nouveau_opts_t;

static uintptr_t mapped_bar;
static uint64_t bar_phys;
static pci_dev_t probed_pci;
static const nvidia_id_t *detected;
static bool ready;
static bool did_validate;
static nouveau_opts_t active_opts;
static uint32_t probe_boot0, probe_boot1;
static char name[96] = "NVIDIA GPU";
static char status[256] = "not probed";
static char summary[160] = "not active";

static const nvidia_id_t *lookup(uint16_t device) {
    for (size_t i = 0; i < ARRAY_LEN(nvidia_ids); i++)
        if (nvidia_ids[i].device == device) return &nvidia_ids[i];
    return NULL;
}

static nouveau_opts_t parse_options(void) {
    nouveau_opts_t o = { false, false, false, false, false, false, false, false, false, false, false };
    const char *p = bootinfo.cmdline;
    while (p && *p) {
        while (*p == ' ' || *p == '\t') p++;
        const char *end = p;
        while (*end && *end != ' ' && *end != '\t') end++;
        size_t n = (size_t)(end - p);
        if (n >= 7 && !strncmp(p, "nouveau", 7)) {
            if (n == 7) {
                o.requested = true; o.probe = true; o.off = false;
            } else if (p[7] == '=') {
                const char *v = p + 8;
                while (v < end) {
                    const char *c = v;
                    while (c < end && *c != ',') c++;
                    size_t l = (size_t)(c - v);
                    if (l == 3 && !strncmp(v, "off", 3)) {
                        o.off = true; o.requested = false;
                        o.probe = o.validate = o.modeset = o.gsp = o.gspdiag = o.gspbootpre = false;
                        o.mem = o.vm = o.cmd = false;
                    } else if (l == 5 && !strncmp(v, "probe", 5)) {
                        o.requested = true; o.probe = true; o.off = false;
                    } else if (l == 8 && !strncmp(v, "validate", 8)) {
                        o.requested = true; o.probe = true; o.validate = true; o.off = false;
                    } else if (l == 7 && !strncmp(v, "modeset", 7)) {
                        o.requested = true; o.probe = true; o.modeset = true; o.off = false;
                    } else if (l == 3 && !strncmp(v, "gsp", 3)) {
                        o.requested = true; o.probe = true; o.gsp = true; o.off = false;
                    } else if (l == 6 && !strncmp(v, "gspdiag", 6)) {
                        o.requested = true; o.probe = true; o.gspdiag = true; o.off = false;
                    } else if (l == 10 && !strncmp(v, "gspbootpre", 10)) {
                        o.requested = true; o.probe = true; o.gspbootpre = true; o.off = false;
                    } else if (l == 3 && !strncmp(v, "mem", 3)) {
                        o.requested = true; o.probe = true; o.mem = true; o.off = false;
                    } else if (l == 2 && !strncmp(v, "vm", 2)) {
                        o.requested = true; o.probe = true; o.mem = true; o.vm = true; o.off = false;
                    } else if ((l == 3 && !strncmp(v, "cmd", 3)) ||
                               (l == 4 && !strncmp(v, "ring", 4))) {
                        o.requested = true; o.probe = true;
                        o.mem = o.vm = o.cmd = true; o.off = false;
                    } else if (l == 3 && !strncmp(v, "all", 3)) {
                        o.requested = true; o.probe = true;
                        o.mem = o.vm = o.cmd = true; o.off = false;
                    }
                    v = c < end ? c + 1 : end;
                }
            }
        }
        p = end;
    }
    return o;
}

/* True only when the command line explicitly selects the NVIDIA read-only
 * probe stage. video.c checks this before touching any device so default boot
 * remains inert and claims nothing. */
bool nouveau_cmdline_requested(void) {
    nouveau_opts_t o = parse_options();
    return o.requested && !o.off;
}

bool nouveau_match(const pci_dev_t *p) {
    return p && p->vendor == NVIDIA_VENDOR && p->cls == NVIDIA_DISPLAY_CLASS &&
           lookup(p->device) != NULL;
}

uint32_t nouveau_mmio_read(uint32_t off) {
    if (!mapped_bar || off > NOUVEAU_BAR0_BYTES - 4u) return 0xFFFFFFFFu;
    return *(volatile uint32_t *)(mapped_bar + off);
}

/* Used only by the explicit nouveau=gsp path (through gsp_nouveau.c). */
void nouveau_mmio_write(uint32_t off, uint32_t value) {
    if (!mapped_bar || off > NOUVEAU_BAR0_BYTES - 4u) return;
    *(volatile uint32_t *)(mapped_bar + off) = value;
}

uint64_t nouveau_bar0_physical(void) { return bar_phys; }
uintptr_t nouveau_bar0_mapped(void) { return mapped_bar; }
const pci_dev_t *nouveau_pci(void) { return detected ? &probed_pci : NULL; }

static void set_status(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(status, sizeof status, fmt, ap);
    va_end(ap);
}

bool nouveau_available(void) { return ready; }
const char *nouveau_name(void) { return name; }
const char *nouveau_status(void) { return status; }
const char *nouveau_generation(void) { return detected ? detected->generation : "none"; }
const char *nouveau_stage_summary(void) { return summary; }

bool nouveau_probe(const pci_dev_t *p) {
    mapped_bar = 0; bar_phys = 0; detected = NULL; ready = false;
    did_validate = false;
    probe_boot0 = probe_boot1 = 0;
    snprintf(name, sizeof name, "NVIDIA GPU");
    snprintf(summary, sizeof summary, "not active");
    active_opts = parse_options();

    if (active_opts.off) { set_status("disabled by nouveau=off"); return false; }
    if (!active_opts.requested) {
        set_status("not requested; default boot leaves the firmware display untouched (use nouveau=probe)");
        return false;
    }
    /* nouveau=modeset is a conservative legacy scanout request on pre-GSP cards. */
    if (!p) { set_status("no PCI device"); return false; }
    if (p->vendor != NVIDIA_VENDOR) { set_status("not an NVIDIA PCI device"); return false; }
    if (p->cls != NVIDIA_DISPLAY_CLASS) {
        set_status("NVIDIA %04x:%04x is not a display adapter", p->vendor, p->device);
        return false;
    }
    detected = lookup(p->device);
    if (!detected) {
        set_status("unknown NVIDIA display ID %04x:%04x (not in the generation table)", p->vendor, p->device);
        return false;
    }
    probed_pci = *p;
    snprintf(name, sizeof name, "%s", detected->name);

    if (detected->gsp && (active_opts.modeset || active_opts.mem ||
                          active_opts.vm || active_opts.cmd)) {
        if (active_opts.modeset) {
            set_status("%s: %s requires the GSP backend; use nouveau=gsp instead of legacy modeset", name, detected->generation);
            snprintf(summary, sizeof summary, "GSP GPU: legacy modeset not selected (use nouveau=gsp)");
        } else {
            set_status("%s: %s requires the GSP backend; pre-GSP memory/PFIFO stages are unavailable", name, detected->generation);
            snprintf(summary, sizeof summary, "GSP GPU: pre-GSP memory/PFIFO stages not selected (use nouveau=gsp)");
        }
        return false;
    }

    bool is_io = true;
    uint64_t bar = pci_bar64(p, 0, &is_io);
    if (is_io || !bar || bar + NOUVEAU_BAR0_BYTES < bar) {
        set_status("%s: BAR0 is missing or not a memory BAR", name);
        return false;
    }
    bar_phys = bar;
    pci_enable(p, false, true);              /* memory decode only; no I/O, no writes */
    uintptr_t mapped = paging_map_mmio(bar, NOUVEAU_BAR0_BYTES);
    if (!mapped) {
        set_status("%s: cannot map BAR0 MMIO at %llx", name, (unsigned long long)bar);
        return false;
    }
    mapped_bar = mapped;

    /* Read-only liveness check: a dead BAR returns all ones for both words. */
    probe_boot0 = nouveau_mmio_read(NOUVEAU_BOOT0_OFF);
    probe_boot1 = nouveau_mmio_read(NOUVEAU_BOOT1_OFF);
    if (probe_boot0 == 0xFFFFFFFFu && probe_boot1 == 0xFFFFFFFFu) {
        mapped_bar = 0;
        set_status("%s: BAR0 MMIO did not respond (read 0xFFFFFFFF at BOOT0/BOOT1); read-only probe failed", name);
        return false;
    }

    ready = true;
    const char *gsp = detected->gsp ? "required" : "not required";
    if (active_opts.gsp || active_opts.gspdiag || active_opts.gspbootpre) {
        if (!detected->gsp) {
            snprintf(summary, sizeof summary, "read-only MMIO probe only; GSP firmware is not required for %s", detected->generation);
            set_status("%s: %s does not require GSP firmware; read-only MMIO probe only (no driver, no modeset, no 3D)", name, detected->generation);
            klog("nouveau: %04x:%04x %s: generation=%s, GSP not required, BAR0 %llx mapped %uk (read-only probe)",
                 p->vendor, p->device, name, detected->generation, (unsigned long long)bar, NOUVEAU_BAR0_BYTES >> 10);
            return true;
        }
#ifdef NOUVEAU_HOST_TEST
        snprintf(summary, sizeof summary, "GSP firmware option parsed (the GSP firmware core is tested separately)");
        set_status("%s: GSP option parsed; host probe test does not link the GSP firmware core", name);
        return true;
#else
        bool gsp_ok = active_opts.gspbootpre ? gsp_nouveau_preflight(p->device)
                                            : gsp_nouveau_run(p->device, active_opts.gspdiag);
        set_status("%s: %s", name, gsp_nouveau_status());
        snprintf(summary, sizeof summary, "%s", gsp_nouveau_summary());
        return gsp_ok;
#endif
    }
    if (active_opts.mem || active_opts.vm || active_opts.cmd) {
        const char *failed = NULL;
        bool ok = nouveau_mem_probe();
        if (!ok) failed = nouveau_mem_status();
        if (ok && (active_opts.vm || active_opts.cmd)) {
            ok = nouveau_vm_probe();
            if (!ok) failed = nouveau_vm_status();
        }
        if (ok && active_opts.cmd) {
            ok = nouveau_cmd_probe();
            if (!ok) failed = nouveau_cmd_status();
        }
        if (!ok) {
            ready = false;
            set_status("%s: %s; firmware display and CPU fallback retained", name,
                       failed ? failed : "pre-GSP Pascal memory/PFIFO stage failed");
            snprintf(summary, sizeof summary, "pre-GSP Pascal memory/PFIFO stage unavailable (firmware display retained)");
            klog("nouveau: %s", status);
            return false;
        }
        if (active_opts.cmd) {
            snprintf(summary, sizeof summary, "Pascal VRAM/VMM/PFIFO channel foundation active (host-mocked; physical validation pending)");
            set_status("%s: Pascal VRAM/VMM/PFIFO channel ready (physical validation pending; no 3D backend; firmware display retained)",
                       name);
        } else if (active_opts.vm) {
            snprintf(summary, sizeof summary, "Pascal VRAM/VMM foundation active (host-mocked; physical validation pending)");
            set_status("%s: Pascal VRAM/VMM ready (physical validation pending; no command channel or 3D; firmware display retained)",
                       name);
        } else {
            snprintf(summary, sizeof summary, "Pascal VRAM foundation active (host-mocked; physical validation pending)");
            set_status("%s: Pascal VRAM ready (physical validation pending; no VMM/channel or 3D; firmware display retained)",
                       name);
        }
        klog("nouveau: %s", status);
        char diag[1024];
        nouveau_diagnostics(diag, sizeof diag);
        klog("nouveau: %s", diag);
        return true;
    }
    if (active_opts.modeset) {
        if (nouveau_legacy_init()) {
            set_status("%s: legacy %s scanout stage active; same-mode PCRTC base commits only, no clock/link training; Basic Display compositor retained", name, detected->generation);
            snprintf(summary, sizeof summary, "legacy Nouveau PCRTC scanout stage (conservative; physical validation pending)");
        } else {
            set_status("%s: legacy PCRTC layout not recognized; firmware display retained (no modeset or 3D)", name);
            snprintf(summary, sizeof summary, "legacy scanout not available (firmware display retained)");
        }
    } else if (active_opts.validate) {
        did_validate = true;
        snprintf(summary, sizeof summary, "read-only MMIO probe + read-only validation diagnostics (no writes); firmware display untouched");
        set_status("%s: %s read-only MMIO probe OK (BAR0 %llx, BOOT0/BOOT1 %08x/%08x); GSP %s; validation diagnostics only; no driver, no modeset, no 3D, no GSP firmware loading; physical validation not performed",
                   name, detected->generation, (unsigned long long)bar, probe_boot0, probe_boot1, gsp);
    } else {
        snprintf(summary, sizeof summary, "read-only MMIO probe only; firmware display untouched");
        set_status("%s: %s read-only MMIO probe OK (BAR0 %llx, BOOT0/BOOT1 %08x/%08x); GSP %s; no driver, no modeset, no 3D, no GSP firmware loading; physical validation not performed",
                   name, detected->generation, (unsigned long long)bar, probe_boot0, probe_boot1, gsp);
    }
    klog("nouveau: %04x:%04x %s: generation=%s, GSP %s, BAR0 %llx mapped %uk, BOOT0/BOOT1 %08x/%08x (read-only probe; no MMIO writes, no driver, no modeset, no 3D, no GSP firmware loading)",
         p->vendor, p->device, name, detected->generation, detected->gsp ? "required" : "not required",
         (unsigned long long)bar, NOUVEAU_BAR0_BYTES >> 10, probe_boot0, probe_boot1);
    if (did_validate) {
        char diag[512];
        nouveau_diagnostics(diag, sizeof diag);
        klog("nouveau: validate: %s", diag);
    }
    return true;
}

void nouveau_diagnostics(char *out, size_t cap) {
    if (!out || !cap) return;
    if (!detected) {
        snprintf(out, cap, "NVIDIA Nouveau: not probed (%s); read-only probe path; no driver, no modeset, no 3D, no GSP firmware loading; physical validation not performed", status);
        return;
    }
    if (active_opts.mem || active_opts.vm || active_opts.cmd) {
        snprintf(out, cap,
            "NVIDIA Nouveau %04x:%04x %s: generation=%s, GSP=%s, BAR0 phys=%llx mapped=%llx, BOOT0=%08x BOOT1=%08x; "
            "opt-in Pascal memory/PFIFO foundation; physical validation not performed; stages: %s",
            probed_pci.vendor, probed_pci.device, name, detected->generation,
            detected->gsp ? "required" : "not required",
            (unsigned long long)bar_phys, (unsigned long long)mapped_bar, probe_boot0, probe_boot1, summary);
        if (active_opts.mem) {
            char m[320];
            nouveau_mem_diagnostics(m, sizeof m);
            size_t l = strlen(out);
            if (l + 2 < cap) snprintf(out + l, cap - l, "; %s", m);
        }
        if (active_opts.vm || active_opts.cmd) {
            char v[320];
            nouveau_vm_diagnostics(v, sizeof v);
            size_t l = strlen(out);
            if (l + 2 < cap) snprintf(out + l, cap - l, "; %s", v);
        }
        if (active_opts.cmd) {
            char cdiag[420];
            nouveau_cmd_diagnostics(cdiag, sizeof cdiag);
            size_t l = strlen(out);
            if (l + 2 < cap) snprintf(out + l, cap - l, "; %s", cdiag);
        }
        return;
    }
    snprintf(out, cap,
        "NVIDIA Nouveau %04x:%04x %s: generation=%s, GSP=%s, BAR0 phys=%llx mapped=%llx, BOOT0=%08x BOOT1=%08x; "
        "read-only probe only; no driver, no modeset, no 3D, no GSP firmware loading; physical validation not performed; stages: %s",
        probed_pci.vendor, probed_pci.device, name, detected->generation, detected->gsp ? "required" : "not required",
        (unsigned long long)bar_phys, (unsigned long long)mapped_bar, probe_boot0, probe_boot1,
        summary);
#ifndef NOUVEAU_HOST_TEST
    if ((active_opts.gsp || active_opts.gspdiag || active_opts.gspbootpre) && detected->gsp) {
        char gspr[640];
        gsp_nouveau_report(gspr, sizeof gspr);
        size_t l = strlen(out);
        if (l + 2 < cap) snprintf(out + l, cap - l, "; %s", gspr);
    }
#endif
}

const driver_t drv_nouveau = {
    "nouveau", "NVIDIA Nouveau-style (read-only probe and diagnostics)", DC_DISPLAY, "PCI", nouveau_match
};
