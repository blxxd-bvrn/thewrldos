/* USB core: root-port enumeration, standard requests, and the class drivers
 * this system needs. HID keyboards and mice are translated into the PS/2
 * scancodes and packets the rest of the system already understands; mass
 * storage becomes an ordinary SCSI disk in the block layer. What devices send
 * (descriptors, HID report formats and reports, audio formats, storage answers)
 * is read in Rust: rust/src/usbdesc.rs. */
#ifndef WRLD_NO_USB                    /* both editions; -DWRLD_NO_USB leaves USB out */
#include "usb.h"
#include "disk.h"
#include "uac.h"

extern bool usb_audio_playing(void);         /* src/usb/audio.c: a USB stream is actually producing sound */

static usb_dev_t *devices;
static int next_id = 1;
int usb_unsupported;

int usb_count(void) { int n = 0; for (usb_dev_t *d = devices; d; d = d->next) if (!d->gone) n++; return n; }
usb_dev_t *usb_first(void) { return devices; }

static char usb_summary[384];
const char *usb_boot_summary(void) { return usb_summary; }

/* The last few input events, with the interface that produced them. On a
 * machine with no serial port the log-on screen is the only place a report can
 * be seen, so a photo of it says which device moved the pointer or pressed a
 * button nobody touched. */
#define USB_EVENTS 5
static char usb_event[USB_EVENTS][44];
static int usb_nevents, usb_evnext;
static void note_event(const char *s)
{
    snprintf(usb_event[usb_evnext], sizeof usb_event[0], "%s", s);
    usb_evnext = (usb_evnext + 1) % USB_EVENTS;
    if (usb_nevents < USB_EVENTS) usb_nevents++;
}
const char *usb_event_text(void)
{
    static char out[260];
    int len = 0;
    out[0] = 0;
    int start = (usb_evnext - usb_nevents + USB_EVENTS) % USB_EVENTS;
    for (int i = 0; i < usb_nevents; i++) {
        int n = snprintf(out + len, sizeof out - (size_t)len, "%s%s", len ? " | " : "",
                         usb_event[(start + i) % USB_EVENTS]);
        if (n > 0 && len + n < (int)sizeof out) len += n;
    }
    return out;
}

typedef struct { uint8_t bus, dev, fn; int8_t ok; int16_t ports, conn; } ctrl_stat_t;
static ctrl_stat_t cstats[24];
static int ncstats;
void usb_note_controller(const pci_dev_t *pd, int ok, int ports, int connected) {
    if (ncstats >= (int)ARRAY_LEN(cstats)) return;
    ctrl_stat_t *c = &cstats[ncstats++];
    c->bus = pd->bus; c->dev = pd->dev; c->fn = pd->fn;
    c->ok = (int8_t)ok; c->ports = (int16_t)ports; c->conn = (int16_t)connected;
}
static const ctrl_stat_t *cstat_find(const pci_dev_t *pd) {
    for (int i = 0; i < ncstats; i++)
        if (cstats[i].bus == pd->bus && cstats[i].dev == pd->dev && cstats[i].fn == pd->fn)
            return &cstats[i];
    return NULL;
}

/* A short ring of the last USB failures, for the log-on screen. */
static char diag[4][96];
static int ndiag;
void usb_diag(const char *fmt, ...) {
    char b[96];
    va_list ap; va_start(ap, fmt);
    vsnprintf(b, sizeof b, fmt, ap);
    va_end(ap);
    for (int i = 0; i < ndiag; i++) if (!strcmp(diag[i], b)) return;   /* already said */
    if (ndiag < 4) { strlcpy(diag[ndiag], b, sizeof diag[ndiag]); ndiag++; }
    else {
        for (int i = 1; i < 4; i++) memcpy(diag[i - 1], diag[i], sizeof diag[i]);
        strlcpy(diag[3], b, sizeof diag[3]);
    }
}
const char *usb_diag_text(void) {
    static char out[384];
    out[0] = 0;
    for (int i = 0; i < ndiag; i++) {
        if (i) strlcat(out, "; ", sizeof out);
        strlcat(out, diag[i], sizeof out);
    }
    return out;
}
int usb_has_input(void) {
    for (usb_dev_t *d = devices; d; d = d->next)
        if (d->kind == USB_KIND_KEYBOARD || d->kind == USB_KIND_MOUSE) return 1;
    return 0;
}
int usb_has_mouse(void) {
    for (usb_dev_t *d = devices; d; d = d->next) if (d->kind == USB_KIND_MOUSE && !d->gone) return 1;
    return 0;
}
int usb_input_active(void) {
    for (usb_dev_t *d = devices; d; d = d->next)
        if ((d->kind == USB_KIND_KEYBOARD || d->kind == USB_KIND_MOUSE) && d->acted) return 1;
    return 0;
}
/* The log-on screen starts a new session: whether input worked before it was
 * shown (a mouse click in the last one) says nothing about this one. */
void usb_input_reset(void) {
    for (usb_dev_t *d = devices; d; d = d->next)
        if (d->kind == USB_KIND_KEYBOARD || d->kind == USB_KIND_MOUSE) d->acted = false;
}
const char *usb_device_summary(void) {
    static char out[256];
    int len = 0;
    out[0] = 0;
    for (usb_dev_t *d = devices; d; d = d->next) {
        if (d->gone) continue;                 /* an unplugged disk keeps its slot only */
        const char *k = d->kind == USB_KIND_KEYBOARD ? "kbd" : d->kind == USB_KIND_MOUSE ? "mouse"
                      : d->kind == USB_KIND_STORAGE ? "disk" : d->kind == USB_KIND_AUDIO ? "audio"
                      : d->cls == 9 ? "hub" : "dev";
        bool hid = d->kind == USB_KIND_KEYBOARD || d->kind == USB_KIND_MOUSE;
        int n = hid
              ? snprintf(out + len, sizeof out - (size_t)len, "%s%s@%d.%d%s", len ? ", " : "", k,
                         d->addr, d->iface, d->acted ? "*" : "")
              : snprintf(out + len, sizeof out - (size_t)len, "%s%s@%d", len ? ", " : "", k, d->addr);
        if (n > 0 && len + n < (int)sizeof out) len += n;
    }
    return out;
}

/* How far each HID device has got: the interface and endpoint it uses, its
 * vendor and product, interrupt polls and the reports they gave, GET_REPORT
 * answers, the key or buttons its last report holds, that report's length and
 * its bytes. A device that never moves past polls has an endpoint the
 * controller cannot reach; one that answers GET_REPORT is still usable; one
 * whose last report holds a key or a button nobody pressed is the one to look
 * at. */
const char *usb_live_text(void) {
    static char out[1024];
    int len = 0;
    out[0] = 0;
    for (usb_dev_t *d = devices; d; d = d->next) {
        if (d->kind != USB_KIND_KEYBOARD && d->kind != USB_KIND_MOUSE) continue;
        int key = 0;
        if (d->kind == USB_KIND_KEYBOARD)
            for (int i = 2; i < 8; i++) if (d->report[i]) { key = d->report[i]; break; }
        char held[16];
        if (d->kind == USB_KIND_KEYBOARD) snprintf(held, sizeof held, "lk%02x", key);
        else snprintf(held, sizeof held, "bt%x", d->last_btn);
        /* Its protocol and the report length its descriptor gave: a boot
         * interface has a fixed report, a report-protocol one says what it
         * expects, and `k-`/`m-` says the descriptor was not read or had no
         * such field. */
        char pf[28];
        bool keys = d->kind == USB_KIND_KEYBOARD;
        int flen = keys ? (d->fmt.keys.present ? d->fmt.keys.len : -1)
                        : (d->fmt.mouse.present ? d->fmt.mouse.len : -1);
        int fid = keys ? d->fmt.keys.id : d->fmt.mouse.id;
        if (d->boot) snprintf(pf, sizeof pf, " boot");
        else if (flen < 0) snprintf(pf, sizeof pf, " rep %c-", keys ? 'k' : 'm');
        else if (d->fmt.ids) snprintf(pf, sizeof pf, " rep %c%d id%d", keys ? 'k' : 'm', flen, fid);
        else snprintf(pf, sizeof pf, " rep %c%d", keys ? 'k' : 'm', flen);
        int n = snprintf(out + len, sizeof out - (size_t)len,
                         "%s%s@%d.%d%c%s %04x:%04x e%d i%u r%u g%u %s n%u",
                         len ? ", " : "", d->kind == USB_KIND_KEYBOARD ? "kbd" : "mouse",
                         d->addr, d->iface, d->polls ? ' ' : '~', pf, d->vendor, d->product, d->ep_int,
                         (unsigned)d->irq_polls, (unsigned)d->irq_reports, (unsigned)d->ctl_reports,
                         held, (unsigned)d->last_len);
        if (n > 0 && len + n < (int)sizeof out) len += n;
        if (d->last_len > 0 && len + 4 < (int)sizeof out) {
            n = snprintf(out + len, sizeof out - (size_t)len, " rp");
            if (n > 0) len += n;
            for (int i = 0; i < d->last_len && i < 8 && len + 4 < (int)sizeof out; i++)
                len += snprintf(out + len, sizeof out - (size_t)len, " %02x", d->last_rep[i]);
        }
        if (d->odd_n && len + 12 < (int)sizeof out)
            len += snprintf(out + len, sizeof out - (size_t)len, " x%u", (unsigned)d->odd_n);
        if (d->btn_presses && len + 12 < (int)sizeof out)
            len += snprintf(out + len, sizeof out - (size_t)len, " bp%u", (unsigned)d->btn_presses);
    }
    return out;
}

int usb_control(usb_dev_t *d, uint8_t type, uint8_t req, uint16_t value, uint16_t index, void *buf, int len)
{
    return d->hcd->control(d->hcd, d->addr, d->low_speed, type, req, value, index, buf, len);
}
int usb_control_t(usb_dev_t *d, uint8_t type, uint8_t req, uint16_t value, uint16_t index, void *buf,
                  int len, int timeout_ms)
{
    int was = d->hcd->ctl_timeout;
    d->hcd->ctl_timeout = timeout_ms;
    int r = d->hcd->control(d->hcd, d->addr, d->low_speed, type, req, value, index, buf, len);
    d->hcd->ctl_timeout = was;
    return r;
}
int usb_in(usb_dev_t *d, int ep, uint16_t maxpkt, uint8_t *toggle, void *buf, int len, int timeout_ms)
{
    uint8_t *p = buf;
    int done = 0;
    while (done < len) {
        int r = d->hcd->transfer(d->hcd, d->addr, d->low_speed, ep, true, maxpkt, toggle, p + done, len - done, timeout_ms);
        if (r <= 0) return done ? done : r;
        done += r;
    }
    return done;
}
int usb_out(usb_dev_t *d, int ep, uint16_t maxpkt, uint8_t *toggle, const void *buf, int len, int timeout_ms)
{
    const uint8_t *p = buf;
    int done = 0;
    while (done < len) {
        int r = d->hcd->transfer(d->hcd, d->addr, d->low_speed, ep, false, maxpkt, toggle, (void *)(p + done), len - done, timeout_ms);
        if (r <= 0) return done ? done : r;
        done += r;
    }
    return done;
}

static int get_descriptor(usb_hcd_t *h, int addr, bool low, uint8_t type, uint8_t index, void *buf, int len)
{
    /* Some full-speed devices occasionally end a descriptor transfer with a
     * USB_TRANSACTION_ERROR even though enumeration and later transfers work.
     * Retry only a few times, with a short recovery gap, rather than rejecting
     * the device on its first transient failure. */
    int r = -1;
    for (int attempt = 0; attempt < 3; attempt++) {
        r = h->control(h, addr, low, 0x80, 6, (uint16_t)((type << 8) | index), 0, buf, len);
        if (r >= 0) return r;
        if (attempt != 2) {
            uint32_t t0 = timer_ticks();
            while ((int32_t)(timer_ticks() - t0) < 20) task_sleep(1);
        }
    }
    return r;
}

/* Read one whole configuration descriptor (index 0, 1, ...). Returns a fresh
 * buffer the caller frees, its length, and its bConfigurationValue. */
static uint8_t *read_config(usb_hcd_t *h, int addr, bool low, int index, int *len_out, uint8_t *val_out)
{
    uint8_t hdr[9];
    if (get_descriptor(h, addr, low, 2, (uint8_t)index, hdr, 9) < 9) return NULL;
    int total = hdr[2] | (hdr[3] << 8);
    if (total < 9) total = 9;
    int declared = total;
    if (total > 4032) total = 4032;         /* xHCI's control buffer is one page; the others cap lower */
    uint8_t *cfg = kzalloc((size_t)total);
    if (!cfg) return NULL;
    int got = get_descriptor(h, addr, low, 2, (uint8_t)index, cfg, total);
    if (got < 9) { kfree(cfg); return NULL; }
    if (got < total) total = got;           /* a short read: do not walk the zero-filled tail */
    if (total < declared)
        klog("usb: address %d: configuration %d is %d bytes, only %d read", addr, index, declared, total);
    *len_out = total;
    if (val_out) *val_out = hdr[5];
    return cfg;
}

/* How useful a configuration's playback stream is: 2 for class 2 (preferred),
 * 1 for a playable class 1 stream, 0 for none. A device that hides its modern
 * stream, or any playable stream, in a later configuration is found here. */
static int cfg_audio_score(const uint8_t *cfg, int len)
{
    uac_fmt_t f;
    if (!uac_parse(cfg, len, &f)) return 0;
    if (f.version == UAC_VER_2 && f.class2) return 2;
    if (f.version == UAC_VER_1 || f.version == UAC_VER_2) return 1;
    return 0;
}

/* devices that answered but have no class driver here, for the device manager */
static struct { char where[24]; uint16_t vendor, product; uint8_t cls, sub, proto; bool used; } nodrv[16];
static void nodrv_clear(const char *where) { for (unsigned i = 0; i < ARRAY_LEN(nodrv); i++) if (nodrv[i].used && !strcmp(nodrv[i].where, where)) nodrv[i].used = false; }
static void nodrv_set(const char *where, const uint8_t *dev) {
    nodrv_clear(where);
    for (unsigned i = 0; i < ARRAY_LEN(nodrv); i++) if (!nodrv[i].used) {
        nodrv[i].used = true; strlcpy(nodrv[i].where, where, sizeof nodrv[i].where);
        nodrv[i].vendor = dev[8] | (dev[9] << 8); nodrv[i].product = dev[10] | (dev[11] << 8);
        nodrv[i].cls = dev[4]; nodrv[i].sub = dev[5]; nodrv[i].proto = dev[6];
        return;
    }
}
int usb_undriven(int i, const char **where, uint16_t *vendor, uint16_t *product, uint8_t *cls) {
    if (i < 0 || i >= (int)ARRAY_LEN(nodrv) || !nodrv[i].used) return 0;
    *where = nodrv[i].where; *vendor = nodrv[i].vendor; *product = nodrv[i].product;
    cls[0] = nodrv[i].cls; cls[1] = nodrv[i].sub; cls[2] = nodrv[i].proto;
    return 1;
}

static void enumerate_one(usb_hcd_t *h, bool low, const char *where, int root_port, int route,
                          int hub_addr, int hub_port, int speed);
static void hub_attach(usb_dev_t *hub);

/* ---------------- HID ---------------- */
/* HID usage IDs to PS/2 set 1 scancodes; hid_e0 marks the ones that take an E0
 * prefix. A usage with no scancode is a key we do not send. */
static uint8_t hid_scan[0xE8];
static uint8_t hid_e0[0xE8];
/* Last time a HID report actually changed; input polling drops from 125 Hz
 * to 62.5 Hz after a second of silence on an untouched keyboard or mouse. */
static uint32_t hid_active_until;
static void hid_touch(void) { hid_active_until = timer_ticks() + 1000; }
static void hid_key(int usage, uint8_t sc, bool e0) { hid_scan[usage] = sc; hid_e0[usage] = (uint8_t)e0; }
static void hid_init_table(void)
{
    static const uint8_t letters[26] = { 0x1E,0x30,0x2E,0x20,0x12,0x21,0x22,0x23,0x17,0x24,0x25,0x26,0x32,
                                         0x31,0x18,0x19,0x10,0x13,0x1F,0x14,0x16,0x2F,0x11,0x2D,0x15,0x2C };
    static const uint8_t digits[10] = { 0x02,0x03,0x04,0x05,0x06,0x07,0x08,0x09,0x0A,0x0B };
    static const uint8_t keypad[11] = { 0x4F,0x50,0x51,0x4B,0x4C,0x4D,0x47,0x48,0x49,0x52,0x53 };   /* 1..9, 0, . */
    for (int i = 0; i < 26; i++) hid_key(0x04 + i, letters[i], false);
    for (int i = 0; i < 10; i++) hid_key(0x1E + i, digits[i], false);
    hid_key(0x28, 0x1C, false); hid_key(0x29, 0x01, false); hid_key(0x2A, 0x0E, false); hid_key(0x2B, 0x0F, false);
    hid_key(0x2C, 0x39, false); hid_key(0x2D, 0x0C, false); hid_key(0x2E, 0x0D, false); hid_key(0x2F, 0x1A, false);
    hid_key(0x30, 0x1B, false); hid_key(0x31, 0x2B, false); hid_key(0x32, 0x2B, false); hid_key(0x33, 0x27, false);
    hid_key(0x34, 0x28, false); hid_key(0x35, 0x29, false); hid_key(0x36, 0x33, false); hid_key(0x37, 0x34, false);
    hid_key(0x38, 0x35, false); hid_key(0x39, 0x3A, false);
    for (int i = 0; i < 10; i++) hid_key(0x3A + i, (uint8_t)(0x3B + i), false);          /* F1..F10 */
    hid_key(0x44, 0x57, false); hid_key(0x45, 0x58, false);                              /* F11, F12 */
    hid_key(0x49, 0x52, true); hid_key(0x4A, 0x47, true); hid_key(0x4B, 0x49, true);     /* Insert, Home, Page Up */
    hid_key(0x4C, 0x53, true); hid_key(0x4D, 0x4F, true); hid_key(0x4E, 0x51, true);     /* Delete, End, Page Down */
    hid_key(0x4F, 0x4D, true); hid_key(0x50, 0x4B, true);                                /* right, left */
    hid_key(0x51, 0x50, true); hid_key(0x52, 0x48, true);                                /* down, up */
    hid_key(0x54, 0x35, true); hid_key(0x55, 0x37, false); hid_key(0x56, 0x4A, false);   /* keypad / * - */
    hid_key(0x57, 0x4E, false); hid_key(0x58, 0x1C, true);                               /* keypad + Enter */
    for (int i = 0; i < 11; i++) hid_key(0x59 + i, keypad[i], false);
    hid_key(0x64, 0x56, false); hid_key(0x65, 0x5D, true);                               /* non-US \, Menu */
    hid_key(0xE0, 0x1D, false); hid_key(0xE1, 0x2A, false); hid_key(0xE2, 0x38, false);  /* left Ctrl, Shift, Alt */
    hid_key(0xE3, 0x5B, true);  hid_key(0xE4, 0x1D, true);  hid_key(0xE5, 0x36, false);  /* left Win, right Ctrl, Shift */
    hid_key(0xE6, 0x38, true);  hid_key(0xE7, 0x5C, true);                               /* right Alt, Win */
}

static void hid_send_usage(uint8_t usage, bool release)
{
    uint8_t sc = usage < 0xE8 ? hid_scan[usage] : 0;
    if (!sc) return;
    uint8_t code = (uint8_t)(sc | (release ? 0x80 : 0));
    if (hid_e0[usage]) keyboard_scancode_ext(0xE0, code);
    else keyboard_scancode(code);
}

/* A PS/2 keyboard repeats a held key by itself; a USB keyboard only says which
 * keys are down, so the repeat is ours. Modifiers and the lock keys do not. */
#define HID_REPEAT_DELAY 500
#define HID_REPEAT_RATE  33
#define HID_REPEAT_HOLD 3000                    /* silence after which a held key is let go */
static bool hid_repeats(uint8_t u)
{
    return u >= 0x04 && u < 0xE0 && u != 0x39 && u != 0x47 && u != 0x53 && hid_scan[u];
}

/* `rep` is in the boot keyboard layout: modifier bits, a reserved byte, and up
 * to six usages that are held down. A boot keyboard report is eight bytes; a
 * shorter one is something else that reached this endpoint, and taking it as a
 * keyboard would invent keys out of its bytes. */
static void hid_keyboard_report(usb_dev_t *d, const uint8_t *rep, int n)
{
    uint8_t r[8];
    memset(r, 0, sizeof r);
    memcpy(r, rep, (size_t)MIN(n, 8));
    if (n < 3 || r[2] == 0x01) return;                  /* too many keys at once: nothing changed */
    if (n < 8) {
        d->odd_n++;
        if (!d->odd_report) {
            d->odd_report = true;
            klog("usb: kbd at address %d: %d-byte report, not a keyboard's", d->addr, n);
            usb_diag("kbd@%d got %d-byte report", d->addr, n);
        }
        return;
    }
    for (int i = 0; i < 8; i++) if (r[i]) d->acted = true;
    for (int i = 0; i < 8; i++) {
        uint8_t bit = (uint8_t)(1u << i);
        bool was = (d->report[0] & bit) != 0, now = (r[0] & bit) != 0;
        if (now != was) {
            char ev[52];
            snprintf(ev, sizeof ev, "%us kbd@%d.%d %02x%c", (unsigned)(timer_ticks() / 1000), d->addr, d->iface, 0xE0 + i, now ? '+' : '-');
            note_event(ev);
            hid_send_usage((uint8_t)(0xE0 + i), !now);
        }
    }
    for (int j = 2; j < 8; j++) {                       /* keys that came up */
        uint8_t u = d->report[j];
        if (!u) continue;
        bool still = false;
        for (int i = 2; i < 8; i++) if (r[i] == u) still = true;
        if (still) continue;
        {
            char ev[52];
            snprintf(ev, sizeof ev, "%us kbd@%d.%d %02x-", (unsigned)(timer_ticks() / 1000), d->addr, d->iface, u);
            note_event(ev);
        }
        hid_send_usage(u, true);
        if (u == d->rep_usage) d->rep_usage = 0;
    }
    for (int i = 2; i < 8; i++) {                       /* newly pressed keys */
        uint8_t u = r[i];
        if (!u) continue;
        bool seen = false;
        for (int j = 2; j < 8; j++) if (d->report[j] == u) seen = true;
        if (seen) continue;
        {
            char ev[52];
            snprintf(ev, sizeof ev, "%us kbd@%d.%d %02x+", (unsigned)(timer_ticks() / 1000), d->addr, d->iface, u);
            note_event(ev);
        }
        hid_send_usage(u, false);
        if (hid_repeats(u)) {
            d->rep_usage = u;
            d->rep_next = timer_ticks() + HID_REPEAT_DELAY;
            d->rep_seen = timer_ticks();
        }
    }
    /* A keyboard with an idle rate resends its report while a key is held, so
     * the repeat can be confirmed; a device that has gone quiet is not holding
     * anything down, whatever the last report said. */
    if (d->rep_usage) {
        for (int i = 2; i < 8; i++) if (r[i] == d->rep_usage) { d->rep_seen = timer_ticks(); hid_touch(); }
    }
    if (memcmp(d->report, r, 8)) hid_touch();
    memcpy(d->report, r, 8);
}

/* A report that is not this interface's format: counted, and said once, so a
 * machine where one interface is being fed another's reports shows it. */
static void hid_report_odd(usb_dev_t *d, int n)
{
    d->odd_n++;
    if (d->odd_report) return;
    d->odd_report = true;
    klog("usb: %s at address %d: %d-byte report, not its format",
         d->kind == USB_KIND_KEYBOARD ? "keyboard" : "mouse", d->addr, n);
    usb_diag("%s@%d got %d-byte report", d->kind == USB_KIND_KEYBOARD ? "kbd" : "mouse", d->addr, n);
}

/* One input report, as the device sent it. `stale` marks an answer that may be
 * a repeat of the last one: a mouse's buttons are still right, but its movement
 * has already been counted. */
static void hid_report(usb_dev_t *d, const uint8_t *rep, int n, bool stale)
{
    extern void mouse_inject(int dx, int dy, int buttons, int wheel);
    if (!d->seen) {
        d->seen = true;
        klog("usb: %s at address %d is sending reports", d->kind == USB_KIND_KEYBOARD ? "keyboard" : "mouse", d->addr);
    }
    int keep = MIN(n, (int)sizeof d->last_rep);
    memcpy(d->last_rep, rep, (size_t)keep);
    d->last_len = keep;
    int dx = 0, dy = 0, btn = 0, wheel = 0;
    bool mouse = false;
    if (d->boot) {
        if (d->kind == USB_KIND_KEYBOARD) {
            /* a keyboard that kept its report ID despite the boot protocol */
            if (n == 9 && rep[0]) { rep++; n--; }
            hid_keyboard_report(d, rep, n);
            return;
        }
        if (n != 3 && n != 4) {
            /* A boot mouse report is three bytes, or four with a wheel. A
             * keyboard's report reaching this endpoint is eight, and reading it
             * as a mouse would press buttons out of its modifier byte and move
             * the pointer by its key usages. */
            hid_report_odd(d, n);
            return;
        }
        btn = rep[0] & 7; dx = (int8_t)rep[1]; dy = (int8_t)rep[2];
        if (n >= 4) { int8_t w = (int8_t)rep[3]; if (w >= -8 && w <= 8) wheel = w; }
        mouse = true;
    } else {
        int id = 0;
        if (d->fmt.ids) {                                /* the report ID says which report this is */
            if (n < 2) return;
            id = rep[0]; rep++; n--;
        }
        if (d->fmt.mouse.present && id == d->fmt.mouse.id) {
            mouse = hid_decode_mouse(&d->fmt, rep, n, &dx, &dy, &btn, &wheel);
        } else if (d->fmt.keys.present && id == d->fmt.keys.id) {
            uint8_t keys[8];
            if (hid_decode_keys(&d->fmt, rep, n, keys)) hid_keyboard_report(d, keys, 8);
        }
    }
    if (!mouse) return;
    if (stale) dx = dy = wheel = 0;
    btn &= 7;
    int prev_btn = d->last_btn & 7;
    if (btn && !prev_btn) d->btn_presses++;
    d->last_btn = (uint8_t)btn;
    /* A GET_REPORT fallback can answer with the same idle report over and
     * over. Do not push a no-op into the PS/2 mouse queue: mouse_inject()
     * marks the pointer changed unconditionally, which woke the GUI task on
     * every stale report for a machine with a mouse sitting still. */
    bool changed = dx || dy || wheel || btn != prev_btn;
    if (changed) {
        hid_touch();
        char ev[52];
        snprintf(ev, sizeof ev, "%us mouse@%d.%d b%x %d,%d%s", (unsigned)(timer_ticks() / 1000),
                 d->addr, d->iface, btn, dx, dy, wheel ? " w" : "");
        note_event(ev);
        d->acted = true;
    }
    if (!changed) return;
    /* HID counts Y downwards and the wheel away from the user; the mouse code
     * takes PS/2 packets, which count both the other way. */
    mouse_inject(dx, -dy, btn, -CLAMP(wheel, -8, 8));
}

/* One report from an endpoint that more than one interface named. Every such
 * interface is offered it, but it is delivered to only the one whose format it
 * is in: a keyboard's eight bytes are not a mouse's four, and a report ID names
 * its interface outright. A report that fits no interface is still given to the
 * endpoint's owner, which is where it came from; its own decoder decides. */
static int hid_report_fit(const usb_dev_t *d, const uint8_t *rep, int n)
{
    int kind = d->kind == USB_KIND_KEYBOARD ? HID_REPORT_KEYBOARD : HID_REPORT_MOUSE;
    if (hid_report_kind(&d->fmt, d->boot, kind, rep, n) == HID_REPORT_NONE) return 0;
    if (d->boot) return 2;                     /* a boot report's length is exact */
    int len = kind == HID_REPORT_KEYBOARD ? d->fmt.keys.len : d->fmt.mouse.len;
    int have = d->fmt.ids ? n - 1 : n;
    return len && have == len ? 2 : 1;         /* padded reports still fit, but loosely */
}

static void hid_report_shared(usb_dev_t *owner, const uint8_t *rep, int n, bool stale)
{
    usb_dev_t *pick[2] = { NULL, NULL };       /* the keyboard, the mouse */
    int score[2] = { 0, 0 };
    for (usb_dev_t *e = devices; e; e = e->next) {
        if (e->gone || (e->kind != USB_KIND_KEYBOARD && e->kind != USB_KIND_MOUSE)) continue;
        if (e->hcd != owner->hcd || e->addr != owner->addr || e->ep_int != owner->ep_int) continue;
        int k = e->kind == USB_KIND_KEYBOARD ? 0 : 1;
        int fit = hid_report_fit(e, rep, n);
        if (!fit) continue;
        if (fit > score[k] || (fit == score[k] && e == owner)) { pick[k] = e; score[k] = fit; }
    }
    if (pick[0] && pick[1]) {
        /* One report cannot be both kinds when one interface's format is an
         * exact fit for it: that is whose report it is. Otherwise a length
         * still tells them apart in the common case — a key report is eight
         * bytes or more, a mouse's four or fewer — and past that the endpoint's
         * owner settles it. */
        if (score[0] != score[1]) {
            if (score[0] > score[1]) pick[1] = NULL;
            else pick[0] = NULL;
        } else if (score[0] == 1 && n >= 8) {
            pick[1] = NULL;
        } else if (score[0] == 1 && n <= 4) {
            pick[0] = NULL;
        } else if (owner != pick[1]) {
            pick[1] = NULL;
        } else {
            pick[0] = NULL;
        }
    }
    if (pick[0]) hid_report(pick[0], rep, n, stale);
    else if (pick[1]) hid_report(pick[1], rep, n, stale);
    else hid_report(owner, rep, n, stale);
}

/* ---------------- mass storage: bulk-only transport ---------------- */
typedef struct PACKED {
    uint32_t sig, tag, dlen;
    uint8_t flags, lun, cblen;
    uint8_t cdb[16];
} cbw_t;

typedef struct stor {
    usb_dev_t *dev;
    blkdev_t *blk;
    struct stor *next;
    uint64_t blocks64;                  /* capacity in native blocks */
    uint32_t blocks, bsize;             /* clamped blocks for legacy/optical bookkeeping */
    int iface;                          /* interface number for Bulk-Only Mass Storage Reset */
    uint32_t resets, retries;           /* recovery counters, mirrored into blk_info */
    uint32_t last_in_len;               /* bytes received by the last IN data phase */
    uint8_t lun, sense_key, sense_asc, sense_ascq;
    bool rw16;                          /* device needs READ/WRITE(16) */
} stor_t;

static stor_t *stors;                   /* every disk made here, for hotplug cleanup */
static volatile int stor_locks[128];    /* one lock per USB address, shared by its LUNs */

static uint32_t stor_be32(const uint8_t *p)
{
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}
static uint64_t stor_be64(const uint8_t *p)
{
    return (uint64_t)stor_be32(p) << 32 | stor_be32(p + 4);
}
static uint32_t stor_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}
static void stor_put_be32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);  p[3] = (uint8_t)v;
}
static uint32_t stor_max_blocks(uint32_t bsize)
{
    uint32_t n = 65536u / bsize;
    if (n < 1) n = 1;
    if (n > 0xFFFFu) n = 0xFFFFu;
    return n;
}
static void stor_delay_ms(uint32_t ms)
{
    uint32_t t0 = timer_ticks();
    while ((int32_t)(timer_ticks() - t0) < (int32_t)ms) task_sleep(1);
}
static void stor_sync_stats(stor_t *s)
{
    if (!s->blk) return;
    s->blk->info.resets = s->resets;
    s->blk->info.retries = s->retries;
}

/* Bulk IN that accepts a short packet: SCSI INQUIRY/VPD may legitimately send
 * less than the allocation length, and the next packet on the pipe is the CSW. */
static int stor_bulk_in(usb_dev_t *d, void *buf, uint32_t len, uint32_t *got_out)
{
    uint8_t *p = buf;
    uint32_t got = 0;
    if (got_out) *got_out = 0;
    while (got < len) {
        uint32_t chunk = len - got;
        if (chunk > 4096) chunk = 4096;
        int r = d->hcd->transfer(d->hcd, d->addr, d->low_speed, d->ep_in, true,
                                 d->maxpkt_in, &d->toggle_in, p + got, (int)chunk, 5000);
        if (r < 0) { if (got_out) *got_out = got; return -1; }
        if (r > (int)chunk) r = (int)chunk;
        got += (uint32_t)r;
        if ((uint32_t)r < chunk) break;              /* short packet or ZLP ends the phase */
    }
    if (got_out) *got_out = got;
    return 0;
}
static int stor_bulk_out(usb_dev_t *d, const void *buf, uint32_t len, int timeout_ms)
{
    const uint8_t *p = buf;
    uint32_t done = 0;
    while (done < len) {
        uint32_t chunk = len - done;
        if (chunk > 4096) chunk = 4096;
        int r = d->hcd->transfer(d->hcd, d->addr, d->low_speed, d->ep_out, false,
                                 d->maxpkt_out, &d->toggle_out, (void *)(p + done), (int)chunk, timeout_ms);
        if (r != (int)chunk) return -1;
        done += chunk;
    }
    return 0;
}

/* One BOT transaction: CBW, optional data phase, CSW. Returns 0 when a valid
 * CSW arrived (its status is stored in *csw_status: 0 good, 1 failed, 2 phase),
 * -1 on a stall/transport failure or an invalid/mismatched CSW. */
static int stor_bot_once(stor_t *s, const uint8_t *cdb, int cdblen,
                         void *buf, uint32_t len, bool in, uint8_t *csw_status)
{
    usb_dev_t *d = s->dev;
    s->last_in_len = 0;
    if (d->gone || !d->ep_in || !d->ep_out) return -1;
    d->toggle_in = d->toggle_out = 0;                /* both toggles reset at each command */
    cbw_t cbw;
    memset(&cbw, 0, sizeof cbw);
    static uint32_t bot_tag;
    uint32_t tag = ++bot_tag;
    if (!tag) tag = ++bot_tag;
    cbw.sig = 0x43425355u;
    cbw.tag = tag;
    cbw.dlen = len;
    cbw.flags = in ? 0x80 : 0x00;
    cbw.lun = s->lun;
    cbw.cblen = (uint8_t)cdblen;
    memcpy(cbw.cdb, cdb, (size_t)cdblen);
    if (stor_bulk_out(d, &cbw, sizeof cbw, 2000) < 0) return -1;

    if (len) {
        if (in) {
            uint32_t got = 0;
            if (stor_bulk_in(d, buf, len, &got) < 0) return -1;
            s->last_in_len = got;
        } else {
            if (stor_bulk_out(d, buf, len, 5000) < 0) return -1;
        }
    }
    uint8_t csw[13];
    uint32_t got = 0;
    if (stor_bulk_in(d, csw, sizeof csw, &got) < 0 || got != (uint32_t)sizeof csw) return -1;
    if (stor_le32(csw) != 0x53425355u || stor_le32(csw + 4) != tag) return -1;
    uint8_t stat = csw[12];
    if (stat > 2) return -1;
    if (csw_status) *csw_status = stat;
    return 0;
}

/* Bulk-Only Mass Storage Reset, then clear ENDPOINT_HALT on both bulk pipes. */
static void stor_bot_reset(stor_t *s)
{
    usb_dev_t *d = s->dev;
    if (d->gone) return;
    if (d->ep_in && d->ep_out) {
        usb_control(d, 0x21, 0xFF, 0, (uint16_t)s->iface, NULL, 0);
        usb_control(d, 0x02, 0x01, 0, (uint16_t)(d->ep_in | 0x80), NULL, 0);
        usb_control(d, 0x02, 0x01, 0, (uint16_t)d->ep_out, NULL, 0);
    }
    d->toggle_in = d->toggle_out = 0;
    s->resets++;
    stor_sync_stats(s);
    stor_delay_ms(10);
}

static int stor_request_sense(stor_t *s, uint8_t sense[18])
{
    static const uint8_t cdb[6] = { 0x03, 0, 0, 0, 18, 0 };
    uint8_t csw = 0;
    memset(sense, 0, 18);
    int r = stor_bot_once(s, cdb, 6, sense, 18, true, &csw);
    if (r < 0) return -1;
    if (csw != 0) return (int)csw;
    return 0;
}

/* Sense-aware command path. 0 good, 2 CHECK CONDITION, 8 BUSY, -1 transport
 * failure. A device that was just plugged in (or reset) reports UNIT ATTENTION
 * or NOT READY/BECOMING READY: retry those a few times. Phase errors, stalls
 * and invalid CSWs get BOT reset recovery, at most twice per command. */
static int stor_cmd(stor_t *s, const uint8_t *cdb, int cdblen,
                    void *buf, uint32_t len, bool in)
{
    usb_dev_t *d = s->dev;
    int resets = 0, retries = 0;
    s->sense_key = s->sense_asc = s->sense_ascq = 0;
    for (;;) {
        if (d->gone) return -1;
        uint8_t csw = 0;
        int r = stor_bot_once(s, cdb, cdblen, buf, len, in, &csw);
        if (r < 0) {
            if (resets < 2) { stor_bot_reset(s); resets++; continue; }
            if (s->blk) blk_set_error(s->blk, "USB BOT transport failure (cmd %02x)", cdb[0]);
            return -1;
        }
        if (csw == 0) return 0;
        if (csw == 2) {                              /* phase error: reset recovery */
            if (resets < 2) { stor_bot_reset(s); resets++; continue; }
            if (s->blk) blk_set_error(s->blk, "USB BOT phase error (cmd %02x)", cdb[0]);
            return -1;
        }
        if (csw != 1) {
            if (resets < 2) { stor_bot_reset(s); resets++; continue; }
            return -1;
        }
        uint8_t sense[18];
        int sr = stor_request_sense(s, sense);
        if (sr < 0) {
            if (resets < 2) { stor_bot_reset(s); resets++; continue; }
            return -1;
        }
        if (sr > 0) {
            if (sr == 2 && resets < 2) { stor_bot_reset(s); resets++; continue; }
            if (s->blk) blk_set_error(s->blk, "USB BOT cmd %02x failed; REQUEST SENSE status %d", cdb[0], sr);
            return 2;
        }
        s->sense_key = sense[2] & 0x0F;
        s->sense_asc = sense[12];
        s->sense_ascq = sense[13];
        bool no_sense = s->sense_key == 0 && s->sense_asc == 0 && s->sense_ascq == 0;
        bool ua = s->sense_key == 6;
        bool not_ready = s->sense_key == 2 && s->sense_asc == 0x04;
        if (s->blk)
            blk_set_error(s->blk, "USB BOT cmd %02x: sense %02x/%02x/%02x",
                          cdb[0], s->sense_key, s->sense_asc, s->sense_ascq);
        if ((no_sense || ua || not_ready) && retries < 3) {
            retries++;
            s->retries++;
            stor_sync_stats(s);
            stor_delay_ms(50);
            continue;
        }
        if (no_sense) return 8;                      /* BUSY */
        return 2;                                    /* CHECK CONDITION */
    }
}

static bool stor_rw(blkdev_t *b, uint64_t blk, uint32_t n, void *buf, bool wr)
{
    stor_t *s = b->priv;
    usb_dev_t *d = s->dev;
    if (d->gone) return false;                   /* unplugged: its address may belong to another device */
    if (!n) return true;
    if (blk > s->blocks64 || (uint64_t)n > s->blocks64 - blk) return false;
    uint32_t maxb = stor_max_blocks(s->bsize);
    if (n > maxb || (uint64_t)n * s->bsize > 65536u) {
        if (s->blk) blk_set_error(s->blk, "USB BOT request too large (%u blocks)", n);
        return false;
    }
    uint32_t bytes = (uint32_t)((uint64_t)n * s->bsize);
    uint8_t cdb[16];
    memset(cdb, 0, sizeof cdb);
    int cl;
    if (!s->rw16 && blk <= 0xFFFFFFFFull && (uint64_t)n <= 0x100000000ull - blk) {
        cdb[0] = wr ? 0x2A : 0x28;
        stor_put_be32(cdb + 2, (uint32_t)blk);
        cdb[7] = (uint8_t)(n >> 8);
        cdb[8] = (uint8_t)n;
        cl = 10;
    } else {
        cdb[0] = wr ? 0x8A : 0x88;
        stor_put_be32(cdb + 2, (uint32_t)(blk >> 32));
        stor_put_be32(cdb + 6, (uint32_t)blk);
        stor_put_be32(cdb + 10, n);
        cl = 16;
    }
    int r = stor_cmd(s, cdb, cl, buf, bytes, !wr);
    if (r != 0) return false;
    if (!wr && s->last_in_len != bytes) {
        if (s->blk) blk_set_error(s->blk, "USB BOT short read (%u of %u bytes)", s->last_in_len, bytes);
        return false;
    }
    return true;
}
static bool stor_read(blkdev_t *b, uint64_t blk, uint32_t n, void *buf)
{
    return stor_rw(b, blk, n, buf, false);
}
static bool stor_write(blkdev_t *b, uint64_t blk, uint32_t n, const void *buf)
{
    return stor_rw(b, blk, n, (void *)buf, true);
}
static bool stor_flush(blkdev_t *b)
{
    stor_t *s = b->priv;
    if (s->dev->gone) return false;
    uint8_t cdb[10] = { 0x35, 0, 0, 0, 0, 0, 0, 0, 0, 0 };   /* SYNCHRONIZE CACHE(10) */
    int r = stor_cmd(s, cdb, 10, NULL, 0, false);
    if (r != 0) {
        if (s->blk) blk_set_error(s->blk, "USB BOT SYNCHRONIZE CACHE failed (%d)", r < 0 ? -1 : r);
        return false;
    }
    return true;
}
static const blkops_t stor_ops = { stor_read, stor_write, stor_flush };
/* a USB CD/DVD drive: packet commands go through the same bulk-only transport */
static int stor_packet(blkdev_t *b, const uint8_t *cdb, void *buf, uint32_t len)
{
    stor_t *s = b->priv;
    if (s->dev->gone) return -1;
    uint8_t op = cdb[0]; int cl = op < 0x20 ? 6 : op < 0x60 ? 10 : 12;
    int r = stor_cmd(s, cdb, cl, buf, len, true);
    return r == 0 ? 0 : r < 0 ? -1 : 2;
}
static int stor_media(blkdev_t *b)
{
    stor_t *s = b->priv;
    int r = optical_media(b, stor_packet);
    uint64_t blocks = b->total_sectors / 4;
    s->blocks64 = blocks;
    s->blocks = (uint32_t)MIN(blocks, 0xFFFFFFFFull);
    return r;
}
static bool stor_eject(blkdev_t *b) { return optical_eject(b, stor_packet); }

static void stor_read_vpd_serial(stor_t *s)
{
    blkdev_t *b = s->blk;
    if (!b) return;
    uint8_t vpd[64];
    memset(vpd, 0, sizeof vpd);
    uint8_t cdb[6] = { 0x12, 1, 0x80, 0, 64, 0 };           /* INQUIRY EVPD page 0x80 */
    if (stor_cmd(s, cdb, 6, vpd, sizeof vpd, true) != 0) return;
    uint32_t got = MIN(s->last_in_len, (uint32_t)sizeof vpd);
    if (got < 4) return;
    uint32_t plen = ((uint32_t)vpd[2] << 8) | vpd[3];
    if (plen > got - 4) plen = got - 4;
    uint32_t start = 0, end = plen;
    while (start < end && (vpd[4 + start] == ' ' || vpd[4 + start] == 0)) start++;
    while (end > start && (vpd[4 + end - 1] == ' ' || vpd[4 + end - 1] == 0)) end--;
    int k = 0;
    for (uint32_t i = start; i < end && k < (int)sizeof(b->info.serial) - 1; i++) {
        uint8_t c = vpd[4 + i];
        b->info.serial[k++] = (c >= 0x20 && c < 0x7F) ? (char)c : '?';
    }
    b->info.serial[k] = 0;
}

static void stor_fill_model(const uint8_t inquiry[36], blkdev_t *b)
{
    usb_inquiry_model(inquiry, b->model, sizeof b->model);
    int k = 0;
    for (int i = 32; i < 36 && k < (int)sizeof(b->info.firmware) - 1; i++) {
        uint8_t c = inquiry[i];
        if (c >= 0x20 && c < 0x7F) b->info.firmware[k++] = (char)c;
    }
    while (k > 0 && b->info.firmware[k - 1] == ' ') k--;
    b->info.firmware[k] = 0;
}

static void stor_init_info(blkdev_t *b, uint32_t bsize, uint64_t features)
{
    b->info.features = features | BLK_F_FLUSH | BLK_F_SENSE | BLK_F_HOTPLUG;
    if (bsize != 512) b->info.features |= BLK_F_RMW;
    b->info.physical_bsize = bsize;
    b->info.alignment_offset = 0;
    b->info.queues = 1;
    b->info.queue_depth = 1;
    b->info.health = BLK_HEALTH_UNKNOWN;
    strlcpy(b->info.transport, "USB BOT", sizeof b->info.transport);
}

static void stor_link(stor_t *s, blkdev_t *b)
{
    usb_dev_t *d = s->dev;
    s->blk = b;
    s->next = stors;
    stors = s;
    d->kind = USB_KIND_STORAGE;
    if (!d->disk) d->disk = b;
    b->io_lock_ptr = &stor_locks[(unsigned)d->addr & 127u];
    b->info.resets = s->resets;
    b->info.retries = s->retries;
}

static int stor_probe_lun(stor_t *s)
{
    uint8_t inquiry[36];
    memset(inquiry, 0, sizeof inquiry);
    uint8_t inq[6] = { 0x12, 0, 0, 0, 36, 0 };                /* INQUIRY */
    int ir = stor_cmd(s, inq, 6, inquiry, 36, true);
    if (ir != 0) {
        if (s->lun == 0) klog("usb-storage: INQUIRY failed (%d)", ir);
        return 0;
    }
    if ((inquiry[0] >> 5) != 0) return 0;                     /* no device at this LUN */
    uint8_t type = inquiry[0] & 0x1F;
    if (type != 0 && type != 5 && type != 14) return 0;       /* disk, CD/DVD, RBC */

    if (type == 5) {                                          /* CD/DVD drive: the disc may be out */
        blkdev_t *b = blk_register();
        if (!b) return 0;
        s->bsize = 2048;
        s->blocks = s->blocks64 = 0;
        s->blk = b;
        b->ops = &stor_ops; b->priv = s; b->bsize = 2048;
        b->max_blocks = stor_max_blocks(2048);
        b->kind = "USB"; b->driver = "cdrom"; b->lun = (int)s->lun;
        b->removable = b->optical = true; b->media = stor_media; b->eject = stor_eject;
        b->model[0] = 0;
        stor_fill_model(inquiry, b);
        stor_init_info(b, 2048, 0);
        stor_read_vpd_serial(s);
        stor_media(b);
        stor_link(s, b);
        b->info.resets = s->resets;
        b->info.retries = s->retries;
        blk_commit(b);
        klog("usb-storage: CD/DVD drive %s (lun %u)", b->model, (unsigned)s->lun);
        return 1;
    }

    uint8_t cap[8];
    memset(cap, 0, sizeof cap);
    uint8_t rc[10] = { 0x25, 0, 0, 0, 0, 0, 0, 0, 0, 0 };     /* READ CAPACITY(10) */
    int rr = stor_cmd(s, rc, 10, cap, 8, true);
    if (rr != 0) { klog("usb-storage: lun %u: READ CAPACITY failed (%d)", (unsigned)s->lun, rr); return 0; }
    uint32_t blocks32 = 0, bsize = 0;
    if (!usb_read_capacity(cap, &blocks32, &bsize)) {
        klog("usb-storage: lun %u: %u-byte blocks unsupported", (unsigned)s->lun, bsize);
        return 0;
    }
    uint32_t last10 = stor_be32(cap);
    uint64_t blocks64 = (uint64_t)blocks32;
    bool rw16 = false, fallback = false;
    if (last10 == 0xFFFFFFFFu) {
        uint8_t rc16[16];
        memset(rc16, 0, sizeof rc16);
        rc16[0] = 0x9E; rc16[1] = 0x10;                       /* READ CAPACITY(16) */
        stor_put_be32(rc16 + 10, 32);
        uint8_t cap16[32];
        memset(cap16, 0, sizeof cap16);
        int r16 = stor_cmd(s, rc16, 16, cap16, 32, true);
        bool ok16 = false;
        if (r16 == 0 && s->last_in_len >= 12) {
            uint32_t bs16 = stor_be32(cap16 + 8);
            if (bs16 == 512 || bs16 == 1024 || bs16 == 2048 || bs16 == 4096) {
                uint64_t last = stor_be64(cap16);
                bsize = bs16;
                blocks64 = (last == ~(uint64_t)0) ? last : last + 1;
                rw16 = true;
                ok16 = true;
            }
        }
        if (!ok16) {
            blocks64 = 0x100000000ull;                        /* RC10 saturation: 2^32 blocks */
            rw16 = false;
            fallback = true;
            klog("usb-storage: lun %u: READ CAPACITY(16) failed, using 32-bit capacity", (unsigned)s->lun);
        }
    }
    if (!fallback && blocks64 > 0xFFFFFFFFull) rw16 = true;
    uint32_t spb = bsize / 512;
    uint64_t total;
    if (blocks64 > ~(uint64_t)0 / spb) total = ~(uint64_t)0;
    else total = blocks64 * spb;

    blkdev_t *b = blk_register();
    if (!b) return 0;
    s->blocks64 = blocks64;
    s->blocks = (uint32_t)MIN(blocks64, 0xFFFFFFFFull);
    s->bsize = bsize;
    s->rw16 = rw16;
    s->blk = b;
    b->ops = &stor_ops;
    b->priv = s;
    b->bsize = bsize;
    b->max_blocks = stor_max_blocks(bsize);
    b->total_sectors = total;
    b->sectors = (uint32_t)MIN(total, 0xFFFFFFFFull);
    b->kind = "USB";
    b->driver = "usbstor";
    b->removable = true;                                      /* a flash drive or card reader */
    b->lun = (int)s->lun;
    b->model[0] = 0;
    stor_fill_model(inquiry, b);
    uint64_t feats = 0;
    if (rw16 || total > 0xFFFFFFFFull) feats |= BLK_F_LBA64;
    stor_init_info(b, bsize, feats);
    stor_read_vpd_serial(s);
    stor_link(s, b);
    b->info.resets = s->resets;
    b->info.retries = s->retries;
    blk_commit(b);
    klog("usb-storage: %s, %llu blocks of %u bytes (lun %u%s)", b->model,
         (unsigned long long)s->blocks64, bsize, (unsigned)s->lun, rw16 ? ", LBA64" : "");
    return 1;
}

static void stor_unplug(usb_dev_t *d)
{
    for (stor_t *s = stors; s; s = s->next) {
        if (s->dev != d || !s->blk) continue;
        blk_unregister(s->blk);                    /* structures stay: a volume may still hold them */
        s->blk = NULL;
    }
    d->disk = NULL;
    d->gone = true;
}

static void stor_attach(usb_dev_t *d, int iface)
{
    uint8_t maxlun = 0;
    int mr = usb_control(d, 0xA1, 0xFE, 0, (uint16_t)iface, &maxlun, 1);   /* GET MAX LUN */
    if (mr < 1) maxlun = 0;
    if (maxlun > 15) maxlun = 15;
    int made = 0;
    for (int l = 0; l <= (int)maxlun; l++) {
        if (blk_count() >= BLK_MAX) break;
        stor_t *s = kzalloc(sizeof *s);
        if (!s) break;
        s->dev = d;
        s->lun = (uint8_t)l;
        s->iface = iface;
        if (stor_probe_lun(s)) made++;
        else kfree(s);
    }
    if (!made) klog("usb-storage: no supported LUN on interface %d", iface);
}

/* ---------------- enumeration ---------------- */
static void enumerate_one(usb_hcd_t *h, bool low, const char *where, int root_port, int route,
                          int hub_addr, int hub_port, int speed);
static void hub_port_scan(usb_dev_t *hub, int p);
static void drop_addr(usb_hcd_t *h, int addr);
static bool root_in_use(usb_hcd_t *h, int port);
/* The class, and the bulk and interrupt endpoints, of the interface a storage
 * or hub driver will use: the first one of the device's class (read in Rust). */
static void parse_config(usb_dev_t *d, const uint8_t *cfg, int len, int *iface_out)
{
    usb_cfg_t c = { .cls = d->cls, .subcls = d->subcls, .proto = d->proto, .iface = *iface_out,
                    .ep_int = d->ep_int, .ep_in = d->ep_in, .ep_out = d->ep_out,
                    .maxpkt_int = d->maxpkt_int, .maxpkt_in = d->maxpkt_in, .maxpkt_out = d->maxpkt_out };
    usb_parse_config(&c, cfg, len);
    d->cls = c.cls; d->subcls = c.subcls; d->proto = c.proto; *iface_out = c.iface;
    d->ep_int = c.ep_int; d->ep_in = c.ep_in; d->ep_out = c.ep_out;
    d->maxpkt_int = c.maxpkt_int; d->maxpkt_in = c.maxpkt_in; d->maxpkt_out = c.maxpkt_out;
}

/* One HID interface becomes one keyboard or mouse. A device can have several
 * (a keyboard with a media-key interface, a wireless receiver carrying both a
 * keyboard and a mouse), each with its own endpoint and report format. */
static int hid_attach(const usb_dev_t *tmpl, const hid_iface_t *hi, const char *where)
{
    usb_dev_t *d = kzalloc(sizeof *d);
    if (!d) return 0;
    *d = *tmpl;
    d->name[0] = 0;                              /* a HID node never inherits the audio name */
    d->audio_ok = false; d->audio_state = USB_AUDIO_NONE; d->audio_why[0] = 0;
    d->id = next_id++;
    d->cls = 3; d->subcls = hi->subcls; d->proto = hi->proto;
    d->iface = hi->num; d->ep_int = hi->ep; d->maxpkt_int = hi->maxpkt ? hi->maxpkt : 8;

    int rlen = hi->rlen ? hi->rlen : 256;
    if (rlen > 2048) rlen = 2048;
    uint8_t *rd = kzalloc((size_t)rlen);
    int n = rd ? usb_control(d, 0x81, 6, 0x2200, hi->num, rd, rlen) : 0;
    if (n > 0) hid_parse_format(&d->fmt, rd, n);
    else {
        klog("usb: %04x:%04x at address %d: interface %d: no report descriptor (%d of %d)",
             d->vendor, d->product, d->addr, hi->num, n, rlen);
        usb_diag("iface %d: no report descriptor", hi->num);
    }
    kfree(rd);

    bool boot_kbd = hi->subcls == 1 && hi->proto == 1, boot_mouse = hi->subcls == 1 && hi->proto == 2;
    const char *what;
    if (boot_kbd || (!boot_mouse && d->fmt.keys.present)) {
        d->kind = USB_KIND_KEYBOARD; what = "keyboard";
        /* The boot protocol fixes the report at eight bytes with no report ID. */
        if (boot_kbd) d->boot = usb_control(d, 0x21, 0x0B, 0, hi->num, NULL, 0) >= 0 || !d->fmt.keys.present;
    } else if (boot_mouse || d->fmt.mouse.present) {
        d->kind = USB_KIND_MOUSE; what = "mouse";
        /* A mouse is read the way its own descriptor lays the report out, which
         * is the format every system uses with it; the boot protocol is only for
         * a mouse whose descriptor could not be read. */
        d->boot = !d->fmt.mouse.present;
        if (boot_mouse) usb_control(d, 0x21, 0x0B, d->boot ? 0 : 1, hi->num, NULL, 0);
    } else {
        kfree(d);
        return 0;
    }

    /* Two interfaces of one device can name the same endpoint, and only one of
     * them can move it. The first owns it; the others listen, and every report
     * the owner reads is offered to each of them. Each report is delivered to
     * the interface whose format it is in (a key report from a mouse report, a
     * report ID from another), so an interface is never fed the other's bytes,
     * and a device with a keyboard and a mouse on one pipe keeps both. */
    d->polls = true;
    usb_dev_t *owner = NULL;
    for (usb_dev_t *e = devices; e; e = e->next) {
        if (e->gone || e->hcd != d->hcd || e->addr != d->addr || e->ep_int != d->ep_int) continue;
        if (!owner || e->polls) owner = e;
    }
    if (owner) {
        d->polls = false;
        klog("usb: %04x:%04x at address %d: interface %d listens on endpoint %d, shared with interface %d",
             d->vendor, d->product, d->addr, hi->num, hi->ep, owner->iface);
    }
    /* A keyboard is asked for a report every half second, so one that is held
     * down keeps saying so; a keyboard that stops answering has nothing held,
     * and its repeat must not run for ever. A mouse keeps report-on-change, or
     * an idle resend of its last movement would be counted twice. */
    usb_control(d, 0x21, 0x0A, d->kind == USB_KIND_KEYBOARD ? (125 << 8) : 0, hi->num, NULL, 0);

    d->next = devices; devices = d;
    klog("usb: %s %04x:%04x at address %d (%s%s, interface %d, %s protocol, %d-byte packets)",
         what, d->vendor, d->product, d->addr, where, d->low_speed ? ", low speed" : "",
         hi->num, d->boot ? "boot" : "report", d->maxpkt_int);
    return 1;
}

static bool device_attach(usb_hcd_t *h, int addr, bool low, const uint8_t *dev, const char *where,
                          int root_port, int route, int hub_addr, int hub_port, int speed)
{
    usb_dev_t *d = kzalloc(sizeof *d);
    if (!d) return false;
    d->hcd = h; d->addr = addr; d->low_speed = low; d->speed = speed;
    d->root_port = root_port; d->route = route;
    d->hub_addr = hub_addr; d->hub_port = hub_port;
    d->vendor = (uint16_t)(dev[8] | (dev[9] << 8));
    d->product = (uint16_t)(dev[10] | (dev[11] << 8));
    d->bcdusb = (uint16_t)(dev[2] | (dev[3] << 8));
    d->cls = dev[4]; d->subcls = dev[5]; d->proto = dev[6];
    d->id = next_id++;
    /* Read the first configuration. A device that offers its class 2 stream in a
     * later configuration (some DACs expose class 1 and class 2 as separate
     * configurations) is switched to that one; every other device keeps the first. */
    int total = 0;
    uint8_t cfgval = 1;
    uint8_t *cfg = read_config(h, addr, low, 0, &total, &cfgval);
    if (!cfg) {
        klog("usb: %04x:%04x at address %d (%s): no configuration", d->vendor, d->product, addr, where);
        usb_diag("%s: %04x:%04x no configuration", where, d->vendor, d->product);
        kfree(d);
        return false;
    }
    if (!cfgval) cfgval = 1;
    int ncfg = dev[17] ? dev[17] : 1;
    if (ncfg > 8) ncfg = 8;
    int best_cfg = cfg_audio_score(cfg, total);
    if (ncfg > 1 && best_cfg < 2) {
        for (int ci = 1; ci < ncfg; ci++) {
            int clen = 0; uint8_t cval = 0;
            uint8_t *c = read_config(h, addr, low, ci, &clen, &cval);
            if (!c) continue;
            int sc = cfg_audio_score(c, clen);
            if (sc > best_cfg) {
                klog("usb: %04x:%04x at address %d: %d configurations; configuration %d has the %s playback stream",
                     d->vendor, d->product, addr, ncfg, ci, sc == 2 ? "class 2" : "class 1");
                kfree(cfg);
                cfg = c; total = clen; cfgval = cval ? cval : 1;
                best_cfg = sc;
                if (sc == 2) break;
            } else kfree(c);
        }
    }
    int iface = 0;
    parse_config(d, cfg, total, &iface);
    d->iface = iface;
    hid_iface_t hi[4];
    /* A composite device can put storage or a hub interface before its audio or
     * HID ones, so scan the configuration instead of trusting the first class. */
    int nhid = hid_find_interfaces(cfg, total, hi, (int)ARRAY_LEN(hi));
    d->nhid = (uint8_t)nhid;
    if (nhid > 1)
        klog("usb: %04x:%04x at address %d: %d HID interfaces, so their reports come from their endpoints",
             d->vendor, d->product, addr, nhid);

    if (h->control(h, addr, low, 0x00, 9, cfgval, 0, NULL, 0) < 0) {      /* SET_CONFIGURATION */
        klog("usb: %04x:%04x at address %d (%s): SET_CONFIGURATION(%d) failed", d->vendor, d->product, addr, where, cfgval);
        kfree(cfg);
        kfree(d);
        return false;
    }
    /* An audio device needs its configuration descriptor after the set, to find
     * the streaming alternate setting it must select. A headset can carry an
     * audio output and HID controls on one device, so both are tried: the HID
     * interfaces must not hide the audio one. */
    bool audio = usb_audio_attach(h, d, cfg, total);
    kfree(cfg);

    if (nhid) {                                                      /* HID: one device per interface */
        int made = 0;
        for (int k = 0; k < nhid; k++) made += hid_attach(d, &hi[k], where);
        if (audio) { d->next = devices; devices = d; return true; }
        if (!made)
            klog("usb: %04x:%04x at address %d (%s): HID, but not a keyboard or mouse", d->vendor, d->product, addr, where);
        kfree(d);
        return made > 0;
    }
    if (audio) {
        d->next = devices; devices = d;                              /* visible in the device list */
    } else if (d->cls == 8) {                                        /* mass storage */
        snprintf(d->name, sizeof d->name, "usb-storage");
        d->next = devices; devices = d;                              /* visible to the storage driver */
        stor_attach(d, iface);
        klog("usb: mass storage %04x:%04x at address %d (%s)", d->vendor, d->product, addr, where);
    } else if (d->cls == 9) {                                        /* hub: look behind it */
        d->next = devices; devices = d;
        klog("usb: hub %04x:%04x at address %d (%s)", d->vendor, d->product, addr, where);
        hub_attach(d);
    } else {
        klog("usb: %04x:%04x class %d at address %d (%s): no driver", d->vendor, d->product, d->cls, addr, where);
        kfree(d);
        return false;
    }
    return true;
}

/* A hub is not a device we use directly: power every port, reset the ones with
 * something connected, and enumerate whatever appears there. */
static void hub_attach(usb_dev_t *hub)
{
    uint8_t hd[16];
    int ss = hub->bcdusb >= 0x0300;
    int dtype = ss ? 0x2B : 0x29;                          /* SuperSpeed or USB 2 hub descriptor */
    int hlen = ss ? 12 : 8;
    int hn = 0;
    for (int try = 0; try < 3 && hn < 3; try++) {
        hn = usb_control(hub, 0xA0, 6, (uint16_t)(dtype << 8), 0, hd, hlen);
        if (hn >= 3) break;
        uint32_t t0 = timer_ticks();
        while ((int32_t)(timer_ticks() - t0) < 20) task_sleep(1);
    }
    if (hn < 3) {
        klog("usb: hub at address %d: no hub descriptor", hub->addr);
        usb_diag("hub %d: no descriptor", hub->addr);
        return;
    }
    int ports = hd[2];
    /* xHCI has to know this is a hub, and how many ports it has, before it can
     * route a transfer to anything behind it. */
    if (hub->hcd->hub_info)
        hub->hcd->hub_info(hub->hcd, hub->addr, ports, ss ? 0 : (hd[3] >> 5) & 3);
    if (ports > 8) ports = 8;
    hub->ports = ports;
    hub->hub_next = timer_ticks() + 1000;
    for (int p = 1; p <= ports; p++) {
        usb_control(hub, 0x23, 3, 8, (uint16_t)p, NULL, 0);           /* SET_FEATURE(PORT_POWER) */
        uint32_t t0 = timer_ticks();
        while ((int32_t)(timer_ticks() - t0) < 50) task_sleep(1);
        hub_port_scan(hub, p);
    }
}

/* Enumerate what is on one hub port, if anything. */
static void hub_port_scan(usb_dev_t *hub, int p)
{
    uint8_t st[4];
    if (usb_control_t(hub, 0xA3, 0, 0, (uint16_t)p, st, 4, 200) < 4) return;   /* GET_STATUS */
    if (!(st[0] & 1)) return;                                    /* nothing plugged in */
    usb_control(hub, 0x23, 3, 4, (uint16_t)p, NULL, 0);           /* SET_FEATURE(PORT_RESET) */
    uint32_t t0 = timer_ticks();
    while ((int32_t)(timer_ticks() - t0) < 40) task_sleep(1);
    usb_control(hub, 0x23, 1, 20, (uint16_t)p, NULL, 0);          /* CLEAR_FEATURE(C_PORT_RESET) */
    t0 = timer_ticks();
    while ((int32_t)(timer_ticks() - t0) < 20) task_sleep(1);
    if (usb_control_t(hub, 0xA3, 0, 0, (uint16_t)p, st, 4, 200) < 4) return;
    if (!(st[0] & 1)) return;
    bool ss = hub->bcdusb >= 0x0300;
    bool low = (st[1] & 0x02) != 0;                              /* port status bit 9 */
    int speed = ss ? 4 : (st[1] & 0x04) ? 3 : low ? 2 : 1;       /* SuperSpeed, high, low, full */
    char where[24];
    snprintf(where, sizeof where, "hub %d port %d", hub->addr, p);
    enumerate_one(hub->hcd, low, where, hub->root_port, (hub->route << 4) | p,
                  hub->addr, p, speed);
}

/* The lowest address no live device uses. Addresses are per bus, but a number
 * used on one controller is not offered on another either: nothing is lost by
 * that, and it keeps a device's address and its slot from ever colliding. */
static int usb_free_addr(void)
{
    for (int a = 2; a < 128; a++) {
        bool used = false;
        for (usb_dev_t *d = devices; d && !used; d = d->next)
            if (!d->gone && d->addr == a) used = true;
        if (!used) return a;
    }
    return 0;
}

/* Read one device's descriptors and give it an address. `where` names the port
 * or hub port in the log. */
static void enumerate_one(usb_hcd_t *h, bool low, const char *where, int root_port, int route,
                          int hub_addr, int hub_port, int speed)
{
    uint32_t t0 = timer_ticks();
    while ((int32_t)(timer_ticks() - t0) < 30) task_sleep(1);
    /* xHCI needs a slot (and endpoint 0) before it can move anything */
    if (h->new_device && !h->new_device(h, root_port, route, low, hub_addr, hub_port, speed)) {
        klog("usb: %s: could not prepare the device", where);
        return;
    }
    uint8_t d8[8];
    if (get_descriptor(h, 0, low, 1, 0, d8, 8) < 8) {
        klog("usb: %s: no device descriptor", where);
        usb_diag("%s: no descriptor", where);
        if (h->del_device) h->del_device(h, 0);
        return;
    }
    int addr = usb_free_addr();
    if (!addr) { klog("usb: out of device addresses"); if (h->del_device) h->del_device(h, 0); return; }
    if (h->control(h, 0, low, 0x00, 5, (uint16_t)addr, 0, NULL, 0) < 0) {
        klog("usb: %s: SET_ADDRESS failed", where);
        usb_diag("%s: SET_ADDRESS failed", where);
        if (h->del_device) h->del_device(h, 0);
        return;
    }
    t0 = timer_ticks();
    while ((int32_t)(timer_ticks() - t0) < 10) task_sleep(1);
    uint8_t dev[18];
    if (get_descriptor(h, addr, low, 1, 0, dev, 18) < 18) {
        klog("usb: address %d: descriptor read failed", addr);
        usb_diag("%s: descriptor failed", where);
        if (h->del_device) h->del_device(h, addr);
        return;
    }
    /* A high-speed-capable device that came up full speed (chirp missed) offers
     * only its compatibility class - e.g. a UAC2 codec stuck at UAC1, silent.
     * Re-reset the root port a couple of times to negotiate high speed. */
    if (speed == 1 && hub_addr == 0 && h->port_reset && (uint16_t)(dev[2] | (dev[3] << 8)) >= 0x0200) {
        for (int tries = 0; tries < 2 && speed == 1; tries++) {
            bool low2 = false;
            if (!h->port_reset(h, root_port - 1, &low2)) {
                if (h->del_device) h->del_device(h, addr);
                return;
            }
            int sp2 = h->port_speed ? h->port_speed(h, root_port - 1) : 0;
            if (!sp2) sp2 = low2 ? 2 : 1;
            /* The reset dropped the device to address 0. It also invalidated
             * xHCI's addressed slot, so that controller must allocate a fresh
             * slot and put endpoint 0 back into the default (BSR) state before
             * address 0 can be used again. */
            if (h->del_device) h->del_device(h, addr);
            if (h->new_device && !h->new_device(h, root_port, route, low2, hub_addr, hub_port, sp2)) {
                klog("usb: %s: could not prepare the device after re-reset", where);
                return;
            }
            /* A fresh xHCI slot has no EP0 max-packet value yet. Repeat the
             * initial short read before Address Device programs that slot;
             * otherwise its fallback can be 8 while the device requires 64. */
            if (get_descriptor(h, 0, low2, 1, 0, d8, 8) < 8) {
                klog("usb: %s: no device descriptor after re-reset", where);
                usb_diag("%s: no descriptor after re-reset", where);
                if (h->del_device) h->del_device(h, 0);
                return;
            }
            /* Re-address it every time, even if it is still full speed. */
            if (h->control(h, 0, low2, 0x00, 5, (uint16_t)addr, 0, NULL, 0) < 0) {
                klog("usb: %s: SET_ADDRESS failed after re-reset", where);
                usb_diag("%s: SET_ADDRESS failed after re-reset", where);
                if (h->del_device) h->del_device(h, 0);
                return;
            }
            t0 = timer_ticks();
            while ((int32_t)(timer_ticks() - t0) < 10) task_sleep(1);
            if (get_descriptor(h, addr, low2, 1, 0, dev, 18) < 18) {
                klog("usb: address %d: descriptor read failed after re-reset", addr);
                usb_diag("%s: descriptor failed after re-reset", where);
                if (h->del_device) h->del_device(h, addr);
                return;
            }
            low = low2; speed = sp2;
            if (sp2 != 1) { klog("usb: %s: re-reset negotiated speed %d", where, speed); break; }
        }
    }
    if (!device_attach(h, addr, low, dev, where, root_port, route, hub_addr, hub_port, speed)) {
        /* Name what it is, so a device this kernel cannot use is still visible
         * in the log-on screen's list of last failures. */
        usb_diag("%s: %04x:%04x class %d/%d no driver", where,
                 dev[8] | (dev[9] << 8), dev[10] | (dev[11] << 8), dev[4], dev[5]);
        nodrv_set(where, dev);
        if (h->del_device) h->del_device(h, addr);
    } else nodrv_clear(where);
}

static usb_hcd_t *hcds[8];
static int nhcds;

void usb_attach(usb_hcd_t *h)
{
    if (nhcds < (int)ARRAY_LEN(hcds)) {
        bool known = false;
        for (int i = 0; i < nhcds; i++) if (hcds[i] == h) known = true;
        if (!known) hcds[nhcds++] = h;
    }
    for (int port = 0; port < h->ports && port < 32; port++) {
        bool low = false;
        if (!h->port_reset || !h->port_reset(h, port, &low)) continue;
        /* The port's negotiated speed, so a high-speed device is timed and named
         * as one (an isochronous stream sends every 125 us, not every 1 ms). */
        int speed = h->port_speed ? h->port_speed(h, port) : 0;
        if (!speed) speed = low ? 2 : 1;
        char where[24];
        snprintf(where, sizeof where, "%s port %d", h->name, port + 1);
        enumerate_one(h, low, where, port + 1, 0, 0, 0, speed);
        /* A device with no driver, or one that did not answer, is not tried
         * again for ever: the rescan gives it two more chances. */
        if (!root_in_use(h, port + 1)) h->port_fail[port] = 1;
    }
}

/* ---------------- hotplug ---------------- */
/* Forget one device: every interface of it, and the controller's slot. A disk
 * is left in the list, with its block-device slot, so anything still holding
 * the disk reads a failed transfer instead of freed memory. */
static void drop_addr(usb_hcd_t *h, int addr)
{
    usb_dev_t **pp = &devices;
    while (*pp) {
        usb_dev_t *d = *pp;
        if (d->gone || d->hcd != h || d->addr != addr) { pp = &d->next; continue; }
        if (d->kind == USB_KIND_STORAGE) {
            /* Every disk/LUN of this device leaves the block layer, so none is
             * opened any more; the structures stay because a mounted volume
             * may still hold them. */
            stor_unplug(d);
            pp = &d->next;
            continue;
        }
        if (d->kind == USB_KIND_AUDIO) usb_audio_detach(d);
        *pp = d->next;
        kfree(d);
    }
    if (h->del_device) h->del_device(h, addr);
}

/* A device behind a hub has a route built from one four-bit port number per
 * tier, so a device under `parent` is found by shifting its route right. */
static bool route_under(int route, int parent)
{
    while (route) { if (route == parent) return true; route >>= 4; }
    return false;
}

/* Is anything (a device or a hub with devices on it) at this root port? */
static bool root_in_use(usb_hcd_t *h, int port)
{
    for (usb_dev_t *d = devices; d; d = d->next)
        if (!d->gone && d->hcd == h && d->root_port == port) return true;
    return false;
}

static bool hub_port_in_use(usb_dev_t *hub, int p)
{
    for (usb_dev_t *d = devices; d; d = d->next)
        if (!d->gone && d->hcd == hub->hcd && d->hub_addr == hub->addr && d->hub_port == p) return true;
    return false;
}

/* The deepest device goes first, so a hub is never freed before the devices it
 * was carrying. */
static usb_dev_t *deepest(usb_hcd_t *h, int root_port, bool whole_root, int parent_route)
{
    usb_dev_t *worst = NULL;
    for (usb_dev_t *d = devices; d; d = d->next) {
        if (d->gone || d->hcd != h) continue;
        if (whole_root ? d->root_port != root_port : !route_under(d->route, parent_route)) continue;
        if (!worst || d->route > worst->route) worst = d;
    }
    return worst;
}

static void drop_root(usb_hcd_t *h, int root_port)
{
    for (int guard = 0; guard < 64; guard++) {
        usb_dev_t *worst = deepest(h, root_port, true, 0);
        if (!worst) return;
        drop_addr(h, worst->addr);
    }
}

static void drop_hub_port(usb_dev_t *hub, int p)
{
    int target = (hub->route << 4) | p;
    for (int guard = 0; guard < 64; guard++) {
        usb_dev_t *worst = deepest(hub->hcd, 0, false, target);
        if (!worst) return;
        drop_addr(hub->hcd, worst->addr);
    }
}

/* Look for devices that have gone and for new ones on every root port and hub
 * port. Nothing here resets a port that still has a working device on it. */
static void usb_rescan(void)
{
    uint32_t now = timer_ticks();
    for (int i = 0; i < nhcds; i++) {
        usb_hcd_t *h = hcds[i];
        if (!h->port_up) continue;
        for (int p = 0; p < h->ports && p < 32; p++) {
            bool up = h->port_up(h, p);
            bool used = root_in_use(h, p + 1);
            if (up) h->port_down[p] = 0;
            else {                                    /* nothing on it: a new device may come */
                h->port_fail[p] = 0;
                char w[24]; snprintf(w, sizeof w, "%s port %d", h->name, p + 1);
                nodrv_clear(w);
            }
            if (used && !up) {
                if (++h->port_down[p] < 2) continue;      /* one reading may be a glitch */
                klog("usb: %s port %d: device removed", h->name, p + 1);
                usb_diag("%s p%d removed", h->name, p + 1);
                drop_root(h, p + 1);
                h->port_down[p] = 0;
                h->port_retry[p] = now + 500;
            } else if (!used && up && (int32_t)(now - h->port_retry[p]) >= 0) {
                /* Keep retrying even after repeated failures (internal devices,
                 * e.g. USB audio on a header, cannot be unplugged to clear the
                 * count): back off to 15 s instead of giving up for good. */
                h->port_retry[p] = now + (h->port_fail[p] < 3 ? 1000 : 15000);
                bool low = false;
                if (!h->port_reset || !h->port_reset(h, p, &low)) continue;
                int speed = h->port_speed ? h->port_speed(h, p) : 0;
                if (!speed) speed = low ? 2 : 1;
                char where[24];
                snprintf(where, sizeof where, "%s port %d", h->name, p + 1);
                klog("usb: %s: device connected", where);
                enumerate_one(h, low, where, p + 1, 0, 0, 0, speed);
                if (root_in_use(h, p + 1)) h->port_fail[p] = 0;
                else if (h->port_fail[p] < 100) h->port_fail[p]++;
            }
        }
    }
    /* A hub's own ports, one hub at a time; a hub that stops answering is left
     * alone for a while rather than stalling input every half second. */
    usb_dev_t *hubs[8];
    int nh = 0;
    for (usb_dev_t *d = devices; d && nh < (int)ARRAY_LEN(hubs); d = d->next)
        if (!d->gone && d->cls == 9 && d->ports > 0) hubs[nh++] = d;
    for (int i = 0; i < nh; i++) {
        usb_dev_t *hub = hubs[i];
        /* An earlier hub may have lost this one (a nested hub unplugged), and
         * then the pointer is stale. */
        bool live = false;
        for (usb_dev_t *d = devices; d && !live; d = d->next) if (d == hub) live = true;
        if (!live) continue;
        if ((int32_t)(now - hub->hub_next) < 0) continue;
        hub->hub_next = now + 1000;
        bool hub_ok = true;
        for (int p = 1; p <= hub->ports && p <= 8; p++) {
            uint8_t st[4];
            if (usb_control_t(hub, 0xA3, 0, 0, (uint16_t)p, st, 4, 200) < 4) {
                /* One failed port status read is enough to know the hub is
                 * not answering now; do not spend 200 ms per remaining port
                 * (and do not let a later success reset the backoff count). */
                hub_ok = false;
                if (++hub->hub_fail >= 2) hub->hub_next = now + 5000;
                break;
            }
            bool conn = (st[0] & 1) != 0;
            bool used = hub_port_in_use(hub, p);
            if (!conn) hub->port_tries[p - 1] = 0;
            if (used && !conn) {
                klog("usb: hub %d port %d: device removed", hub->addr, p);
                usb_diag("hub %d p%d removed", hub->addr, p);
                drop_hub_port(hub, p);
            } else if (!used && conn && hub->port_tries[p - 1] < 2) {
                klog("usb: hub %d port %d: device connected", hub->addr, p);
                hub_port_scan(hub, p);
                if (hub_port_in_use(hub, p)) hub->port_tries[p - 1] = 0;
                else hub->port_tries[p - 1]++;            /* no driver, or it did not answer */
            }
        }
        if (hub_ok) hub->hub_fail = 0;
    }
}

/* ---------------- polling and start-up ---------------- */
/* A HID device answers its interrupt endpoint only when something changed, so
 * silence is normal and proves nothing. GET_REPORT is the stand-in for a device
 * whose interrupt endpoint never delivers anything: after a second of silence
 * the current report is asked for directly, at about the rate a mouse reports.
 * A mouse answers with its last report until it has a new one, so a report that
 * has not changed is one movement already counted, not another. Once the
 * interrupt endpoint has delivered a report of its own, it is trusted alone. */
#define HID_SILENT_MS     1000
/* The GET_REPORT fallback is a slow poll for a device whose interrupt endpoint
 * never answers; asking at interrupt-report rates kept a control transfer in
 * flight continuously on an idle device, so keep it at a handful per second. */
#define HID_KBD_CTL_MS     128
#define HID_MOUSE_CTL_MS   128
#define HID_CTL_TIMEOUT_MS  25                  /* short: never hold up other HID devices */
#define HID_CTL_RETRY_MS   500                  /* after a failure */
#define HID_CTL_GIVE_UP      8

/* how many bytes the device's input report is: asking for more than it has is
 * enough to make some devices refuse the request */
static int hid_report_len(const usb_dev_t *d)
{
    int n;
    if (d->boot) n = d->kind == USB_KIND_KEYBOARD ? 8 : MIN((int)d->maxpkt_int, 8);
    else {
        n = d->kind == USB_KIND_MOUSE ? d->fmt.mouse.len : d->fmt.keys.len;
        if (d->fmt.ids) n++;
        if (n <= 1) n = MIN((int)d->maxpkt_int, (int)sizeof d->last_rep);
    }
    if (n < 1) n = 8;
    if (n > (int)sizeof d->last_rep) n = (int)sizeof d->last_rep;
    return n;
}

static void hid_control_poll(usb_dev_t *d)
{
    uint8_t rep[64];
    memset(rep, 0, sizeof rep);
    int id = d->boot ? 0 : d->kind == USB_KIND_MOUSE ? d->fmt.mouse.id : d->fmt.keys.id;
    int want = hid_report_len(d);
    d->ctl_polls++;
    /* Keep the fallback short: it runs in the same task as HID interrupt
     * polling, so a device that never answers must not stall typing. */
    int c = usb_control_t(d, 0xA1, 1, (uint16_t)(0x0100 | id), (uint16_t)d->iface, rep, want, HID_CTL_TIMEOUT_MS);
    if (c <= 0) {
        if (++d->ctl_fail <= 2)
            usb_diag("%s@%d GET_REPORT failed (%d)", d->kind == USB_KIND_KEYBOARD ? "kbd" : "mouse", d->addr, c);
        d->ctl_next = timer_ticks() + HID_CTL_RETRY_MS;
        if (d->ctl_fail >= HID_CTL_GIVE_UP) d->use_control = -1;
        return;
    }
    d->ctl_fail = 0;
    d->use_control = 1;
    d->ctl_reports++;
    /* The answer to "the report of this format" has to be that format's length.
     * A shorter one is some other report (a vendor or stale one), and reading
     * it would turn its bytes into keys or buttons. */
    if (!d->boot && c != want) {
        usb_diag("%s@%d GET_REPORT gave %d of %d bytes", d->kind == USB_KIND_KEYBOARD ? "kbd" : "mouse",
                 d->addr, c, want);
        d->use_control = -1;
        return;
    }
    /* A mouse keeps answering with the same report until it moves, and an
     * interrupt report may already have delivered that one. */
    bool stale = d->last_len && c == d->last_len && !memcmp(rep, d->last_rep, (size_t)c);
    hid_report_shared(d, rep, c, stale);
}

void usb_poll(void)
{
    int ctl_budget = 1;                     /* at most one blocking GET_REPORT per poll */
    for (usb_dev_t *d = devices; d; d = d->next) {
        if (d->kind != USB_KIND_KEYBOARD && d->kind != USB_KIND_MOUSE) continue;
        if (d->rep_usage) {
            uint32_t now = timer_ticks();
            hid_touch();
            if ((int32_t)(now - d->rep_seen) > HID_REPEAT_HOLD) {
                /* Nothing has confirmed the key is still down for seconds: the
                 * device stopped answering, and its key-up will never arrive.
                 * Forget it in the report diff too, or its next real press is
                 * mistaken for a repeat and swallowed. */
                uint8_t u = d->rep_usage;
                hid_send_usage(u, true);
                d->rep_usage = 0;
                for (int i = 2; i < 8; i++) if (d->report[i] == u) d->report[i] = 0;
            } else if ((int32_t)(now - d->rep_next) >= 0) {
                hid_send_usage(d->rep_usage, false);
                d->rep_next = now + HID_REPEAT_RATE;
            }
        }
        /* One transfer per poll, one packet long: an interrupt IN delivers a
         * whole report, and a short one must be taken as it is. The controller
         * drivers treat a short timeout as an interrupt poll: they keep the
         * endpoint armed in hardware and return -2 immediately when no report
         * is ready, so this task never waits for a NAKing device. */
        if (!d->polls) continue;               /* another interface moves this endpoint */
        uint8_t rep[64];
        memset(rep, 0, sizeof rep);
        int len = MIN((int)d->maxpkt_int, (int)sizeof rep);
        d->irq_polls++;
        int n = d->hcd->transfer(d->hcd, d->addr, d->low_speed, d->ep_int, true,
                                 d->maxpkt_int, &d->toggle_int, rep, len, 3);
        if (n > 0) {
            d->irq_reports++;
            d->irq_seen = true;
            hid_report_shared(d, rep, n, false);
            continue;
        }
        /* GET_REPORT is the fallback for a device whose interrupt endpoint has
         * delivered nothing: it asks the interface for its current report. A
         * device with several HID interfaces can answer all of them with one
         * report, and that answer is then not this interface's -- on a receiver
         * with a keyboard and a mouse it is a vendor or stale report, and
         * reading it presses buttons nobody pressed. Their endpoints deliver the
         * real reports, so only a single-interface device is polled this way. */
        if (d->irq_seen || d->use_control < 0 || d->nhid > 1) continue;
        uint32_t now = timer_ticks();
        if (!d->ctl_next) d->ctl_next = now + HID_SILENT_MS + (uint32_t)((unsigned)d->id * 37u % 128u);
        if ((int32_t)(now - d->ctl_next) < 0) continue;
        if (ctl_budget <= 0) continue;      /* leave it due for the next poll */
        ctl_budget--;
        d->ctl_next = now + (d->kind == USB_KIND_MOUSE ? HID_MOUSE_CTL_MS : HID_KBD_CTL_MS);
        hid_control_poll(d);
    }
    usb_audio_poll();                          /* isochronous playback is kept fed from here */
}

static int usb_poll_interval_ms(void)
{
    /* Only an actively playing USB audio stream needs the 2 ms cadence. HID
     * polling at 125 Hz is plenty and avoids continuous wakeups on real
     * hardware; an idle USB audio device still wakes at the HID rate so a
     * stream that starts is noticed promptly, and with nothing present stay
     * asleep and leave port rescans to notice a later plug-in. */
    if (usb_audio_playing()) return 2;
    for (usb_dev_t *d = devices; d; d = d->next)
        if (!d->gone && (d->kind == USB_KIND_KEYBOARD || d->kind == USB_KIND_MOUSE)) {
            /* 125 Hz while input is recent, 62.5 Hz once the device is silent. */
            return (int32_t)(hid_active_until - timer_ticks()) > 0 ? 8 : 16;
        }
    if (usb_audio_present()) return 25;                 /* idle USB audio: start is noticed within 25 ms */
    return 500;                                         /* nothing to poll; port rescan stays at 1 s */
}

static void usb_task(void *arg)
{
    (void)arg;
    uint32_t next = timer_ticks() + 1000;
    for (;;) {
        uint32_t t0 = timer_ticks();
        usb_poll();
        if ((int32_t)(timer_ticks() - t0) >= 150) usb_diag("usb: %u ms polling", timer_ticks() - t0);
        if ((int32_t)(timer_ticks() - next) >= 0) {
            next = timer_ticks() + 1000;
            t0 = timer_ticks();
            usb_rescan();
            if ((int32_t)(timer_ticks() - t0) >= 150) usb_diag("usb: %u ms rescanning", timer_ticks() - t0);
        }
        task_sleep((uint32_t)usb_poll_interval_ms());
    }
}

void usb_init(void)
{
    hid_init_table();
    {   /* say what the machine actually has, so a missing driver is visible */
        pci_dev_t *devs = NULL;
        int n = pci_list(&devs);
        for (int i = 0; i < n; i++) {
            pci_dev_t *pd = &devs[i];
            if (pd->cls != 0x0C || pd->sub != 0x03) continue;
            const char *kind = pd->prog == 0x00 ? "UHCI" : pd->prog == 0x10 ? "OHCI"
                             : pd->prog == 0x20 ? "EHCI" : pd->prog == 0x30 ? "xHCI" : "USB";
            bool ours = pd->prog == 0x00 || pd->prog == 0x10 ||
                        pd->prog == 0x20 || pd->prog == 0x30;
            if (!ours) usb_unsupported++;
            klog("usb: %02x:%02x.%x %04x:%04x %s%s", pd->bus, pd->dev, pd->fn, pd->vendor, pd->device,
                 kind, ours ? "" : " (no driver for this controller yet)");
        }
    }
    /* Intel 7- and 8-series chipsets start with every port wired to EHCI and
     * switch them to xHCI only when asked (XUSB2PR, USB3_PSSEN): ask now, so
     * the xHCI driver sees all speeds and EHCI keeps nothing it cannot reach */
    {
        pci_dev_t *devs = NULL;
        int n = pci_list(&devs);
        for (int i = 0; i < n; i++) {
            pci_dev_t *pd = &devs[i];
            if (pd->vendor != 0x8086 || pd->cls != 0x0C || pd->sub != 0x03 || pd->prog != 0x30) continue;
            /* only the parts that have these registers: Panther Point, Lynx Point (and -LP), Wildcat Point (and -LP) */
            if (pd->device != 0x1E31 && pd->device != 0x8C31 && pd->device != 0x9C31 && pd->device != 0x8CB1 && pd->device != 0x9CB1) continue;
            uint32_t usb3 = pci_cfg_read(pd->bus, pd->dev, pd->fn, 0xDC), usb2 = pci_cfg_read(pd->bus, pd->dev, pd->fn, 0xD4);
            if (!usb3 && !usb2) continue;                           /* not a switchable part */
            if (usb3 == 0xFFFFFFFFu || usb2 == 0xFFFFFFFFu) continue;
            pci_cfg_write(pd->bus, pd->dev, pd->fn, 0xD8, usb3);  /* SuperSpeed on the shared ports */
            pci_cfg_write(pd->bus, pd->dev, pd->fn, 0xD0, usb2);  /* USB 2.0 ports routed to xHCI */
            klog("usb: Intel xHCI %04x: ports switched from EHCI (USB3 %x, USB2 %x)", pd->device, usb3, usb2);
        }
    }
    /* EHCI first: it owns the ports and hands full/low-speed ones to the
     * companion, whose probe comes next and enumerates them. */
    ehci_probe();
    ohci_probe();
    uhci_probe();
    xhci_probe();
    {   /* build the one-line summary after the probes know the result */
        pci_dev_t *devs = NULL;
        int n = pci_list(&devs);
        int len = 0;
        usb_summary[0] = 0;
        for (int i = 0; i < n; i++) {
            pci_dev_t *pd = &devs[i];
            if (pd->cls != 0x0C || pd->sub != 0x03) continue;
            const char *kind = pd->prog == 0x00 ? "UHCI" : pd->prog == 0x10 ? "OHCI"
                             : pd->prog == 0x20 ? "EHCI" : pd->prog == 0x30 ? "xHCI" : "USB";
            const ctrl_stat_t *st = cstat_find(pd);
            int k;
            if (st)
                k = snprintf(usb_summary + len, sizeof usb_summary - (size_t)len,
                             "%s%s %04x:%04x %s %dp/%dc", len ? ", " : "", kind, pd->vendor, pd->device,
                             st->ok ? "ok" : "FAILED", st->ports, st->conn);
            else
                k = snprintf(usb_summary + len, sizeof usb_summary - (size_t)len,
                             "%s%s %04x:%04x", len ? ", " : "", kind, pd->vendor, pd->device);
            if (k > 0 && len + k < (int)sizeof usb_summary) len += k;
        }
        if (!len) snprintf(usb_summary, sizeof usb_summary, "no USB controller found");
        len = (int)strlen(usb_summary);
        snprintf(usb_summary + len, sizeof usb_summary - (size_t)len, "; %d device(s)", usb_count());
    }
    if (nhcds) {
        task_create("usbd", usb_task, NULL, 8192);
        klog("usb: %d device(s)", usb_count());
    }
}
#else
#include "usb.h"
void usb_init(void) {}                          /* built with -DWRLD_NO_USB */
void usb_poll(void) {}
int usb_count(void) { return 0; }
const char *usb_boot_summary(void) { return "USB is not built into this kernel"; }
int usb_has_input(void) { return 0; }
int usb_has_mouse(void) { return 0; }
int usb_input_active(void) { return 0; }
const char *usb_device_summary(void) { return ""; }
const char *usb_live_text(void) { return ""; }
void usb_input_reset(void) { }
void usb_note_controller(const pci_dev_t *pd, int ok, int ports, int connected) { (void)pd; (void)ok; (void)ports; (void)connected; }
int usb_undriven(int i, const char **where, uint16_t *vendor, uint16_t *product, uint8_t *cls) { (void)i; (void)where; (void)vendor; (void)product; (void)cls; return 0; }
void usb_diag(const char *fmt, ...) { (void)fmt; }
const char *usb_diag_text(void) { return ""; }
int usb_unsupported;
#endif
