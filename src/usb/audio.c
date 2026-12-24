/* USB audio, class 1 and 2 playback. The audio control interface says the device is
 * an audio device; the streaming interface's alternate setting carries the
 * format (channels, sample size) and an isochronous OUT endpoint. The samples
 * come from the kernel mixer at the stream's rate; this file chops them into one
 * packet per service interval, keeps a few packets queued on the endpoint, and
 * reaps them as the controller reports them sent. The alternate setting is the
 * one nearest to the default format the Sound page asks for (8 to 96 kHz, 8 to
 * 24-bit): the mixer's 16-bit samples are written at the stream's sample size.
 * Only stereo streams are played. */
#ifndef WRLD_NO_USB                    /* both editions; -DWRLD_NO_USB leaves USB out */
#include "usb.h"
#include "audio.h"
#include "uac.h"

extern bool audio_usb_active(void);      /* src/kernel/audio.c: USB output really has sound to play */

#define UA_PKTS    112                    /* packets kept in flight (over the 8 ms the USB task sleeps) */
#define UA_MAXPKT  1024
#define UA_MAXFRAMES 200                  /* the most frames in one packet: 96 kHz over 2 ms */

typedef struct {
    usb_dev_t *dev;                       /* the audio control interface */
    bool started;
    int stream_if, alt, ep, maxpkt, slot_size, interval_exp;
    int rate, channels, frame_bytes;
    int sample_bytes, bits;               /* each sample in the packet: 1 to 4 bytes */
    bool pcm8, class2;                    /* 8-bit samples unsigned; the class negotiated */
    int version, vfrom;                   /* detected USB Audio class and how */
    int clock, binterval;                 /* class 2 clock entity; the endpoint's bInterval */
    int pkt_bytes, pkt_frames;            /* one service interval, nominal (for the log) */
    int max_frames, esit;                 /* longest packet and its bytes per interval */
    int si, acc;                          /* microframes per interval; fractional frame count */
    int hi_speed;
    uint8_t *slots;                       /* UA_PKTS * slot_size of packet data */
    bool used[UA_PKTS];
    uint64_t trb[UA_PKTS];
    int queued;
    uint32_t played, errors, starved;
    uint32_t errcode[64];                 /* isochronous completion codes, to diagnose clicks */
    bool said, heard;
} ua_t;
static ua_t ua;
/* the configuration, kept to choose another alternate setting later */
static uint8_t *ua_cfg;
static int ua_cfg_len;
/* the default format asked for, and a change waiting for the USB task */
static int want_rate = 48000, want_bits = 16;
static volatile bool want_new;
/* the name a device that is detected but not playing is listed under */
static char ua_idle_name[80];
/* why the last device was not taken (sndinfo and the Sound page show it) */
static char ua_why[112];
#define UA_FAIL(...) do { klog("usb-audio: " __VA_ARGS__); snprintf(ua_why, sizeof ua_why, __VA_ARGS__); } while (0)

/* Class 2 clock source on the playback path. If the path goes through a clock
 * selector, read its current input (GET_CUR, CS=2) and use the source that
 * input feeds; if that fails, use the first input the parser resolved. */
static int ua_uac2_clock(usb_dev_t *d, const uac_fmt_t *f)
{
    if (!f) return 0;
    int clock = f->clock;
    if (f->clock_sel > 0 && f->clock_npins > 0) {
        uint8_t cur = 0;
        uint16_t sidx = (uint16_t)(f->ac | (f->clock_sel << 8));
        if (usb_control(d, 0xA1, 0x01, 0x0200, sidx, &cur, 1) == 1 &&
            cur >= 1 && cur <= f->clock_npins && f->clock_src[cur - 1] > 0)
            clock = f->clock_src[cur - 1];
    }
    return clock;
}
static int ua_uac2_rate(usb_dev_t *d, const uac_fmt_t *f, int wanted)
{
    uint32_t r = (uint32_t)wanted;
    int clock = ua_uac2_clock(d, f);
    if (!clock) return 0;
    int ac = f->ac;
    /* wIndex: the audio control interface in the low byte, the clock entity in the high one */
    uint16_t idx = (uint16_t)(ac | (clock << 8));
    uint32_t cur = 0;
    if (usb_control(d, 0x21, 0x01, 0x0100, idx, &r, 4) == 4) {
        /* a clock can take the request and stay where it was: ask what it runs at */
        if (usb_control(d, 0xA1, 0x01, 0x0100, idx, &cur, 4) == 4 && cur && cur != 0xFFFFFFFFu)
            return (int)cur;
        return wanted;
    }
    if (usb_control(d, 0xA1, 0x01, 0x0100, idx, &cur, 4) == 4 &&   /* not settable: use what it has */
        cur && cur != 0xFFFFFFFFu)
        return (int)cur;
    return 0;
}

/* A feature unit's mute and volume as the two classes address them: wValue has
 * the control selector (1 mute, 2 volume) in the high byte and the channel in
 * the low one, wIndex the control interface in the low byte and the unit in the
 * high one. Class 1 reads the volume range with GET_MIN/GET_MAX (2-byte signed),
 * class 2 with CS_RANGE (sub-ranges, then signed MIN/MAX and the step). Set
 * 0 dB, clamped to what the unit reports. Errors are left to the device. */
static void ua_fu_program(usb_dev_t *d, int ac, bool class2, const uac_fu_t *f)
{
    uint16_t idx = (uint16_t)(ac | (f->unit << 8));
    if (f->volume) {
        int lo = 0, hi = 0, ok = 0;
        if (class2) {
            uint8_t r[8];
            memset(r, 0, sizeof r);
            if (usb_control(d, 0xA1, 0x02, (uint16_t)(0x0200 | f->channel), idx, r, 8) >= 0 &&
                (r[0] | (r[1] << 8)) >= 1) {
                lo = (int16_t)(r[2] | (r[3] << 8));
                hi = (int16_t)(r[4] | (r[5] << 8));
                ok = 1;
            }
        } else {
            uint8_t b[2];
            if (usb_control(d, 0xA1, 0x82, (uint16_t)(0x0200 | f->channel), idx, b, 2) >= 0) {
                lo = (int16_t)(b[0] | (b[1] << 8));
                if (usb_control(d, 0xA1, 0x83, (uint16_t)(0x0200 | f->channel), idx, b, 2) >= 0) {
                    hi = (int16_t)(b[0] | (b[1] << 8));
                    ok = 1;
                }
            }
        }
        /* Set 0 dB even if the range could not be read: leaving the unit at its
         * reset volume (often minimum) is heard as silence. */
        int v = 0;
        if (ok) { if (v < lo) v = lo; if (v > hi) v = hi; }
        uint8_t b[2] = { (uint8_t)v, (uint8_t)(v >> 8) };
        usb_control(d, 0x21, 0x01, (uint16_t)(0x0200 | f->channel), idx, b, 2);
    }
    if (f->mute) {
        uint8_t z = 0;
        usb_control(d, 0x21, 0x01, (uint16_t)(0x0100 | f->channel), idx, &z, 1);
    }
}

/* A packet is one service interval: 1 ms on a full-speed bus (8 microframes),
 * and 2^(bInterval-1) microframes on a high-speed one. The xHCI Interval field
 * is an exponent of 125 us, so a high-speed endpoint's bInterval becomes
 * bInterval-1 (Linux's xhci_parse_exponent_interval) and a full-speed one is
 * whole frames, which is 3. The frame count is kept as a fraction of a frame
 * in 1/8000 units: a whole number of frames every packet would make 44.1 kHz
 * run at 40 or 44 kframes/s. */
static void ua_packet_size(void)
{
    int si = ua.hi_speed ? 1 << ua.interval_exp : 8;    /* microframes per interval */
    if (si > 16) si = 16;                               /* 2 ms: the slowest an audio endpoint asks for */
    if (si < 1) si = 1;
    ua.si = si;
    ua.acc = 0;
    ua.pkt_frames = (ua.rate * si + 4000) / 8000;        /* nominal, for the log */
    if (ua.pkt_frames < 1) ua.pkt_frames = 1;
    ua.max_frames = (ua.rate * si + 7999) / 8000;        /* longest packet: ESIT must hold this */
    if (ua.max_frames < 1) ua.max_frames = 1;
    ua.pkt_bytes = ua.pkt_frames * ua.frame_bytes;
    ua.esit = ua.max_frames * ua.frame_bytes;
}

/* A class 1 stream's rate: the sampling frequency control is addressed to the
 * endpoint (Linux passes just the endpoint address); a device that does not
 * take it there sometimes takes the interface number with it, or on the
 * interface itself. */
static void ua_ep_rate(usb_dev_t *d, int ep, int stream, int rate)
{
    uint8_t fr[3] = { (uint8_t)rate, (uint8_t)(rate >> 8), (uint8_t)(rate >> 16) };
    int rr = usb_control(d, 0x22, 0x01, 0x0100, (uint16_t)ep, fr, 3);
    if (rr < 0) rr = usb_control(d, 0x22, 0x01, 0x0100, (uint16_t)(ep | (stream << 8)), fr, 3);
    if (rr < 0) rr = usb_control(d, 0x21, 0x01, 0x0100, (uint16_t)stream, fr, 3);
    if (rr < 0) klog("usb-audio: the device refused %d Hz, using what it has", rate);
}
/* The mixer treats this as a normal output device; say which USB Audio class
 * it negotiated and how the detector knows, since class 2 is the high-speed
 * path and a wrong protocol is the usual reason a device sounds wrong. */
static const char *ua_ver_name(int v) { return uac_version_name(v); }
static const char *ua_ver_from(int f) { return uac_version_source_name(f); }
static void ua_name(char *name, int cap)
{
    snprintf(name, cap, "USB Audio %s via %s (%s, %d Hz, %d-bit, %dch)", ua_ver_name(ua.version),
             ua_ver_from(ua.vfrom), ua.hi_speed ? "high speed" : "full speed", ua.rate,
             ua.bits, ua.channels);
}

/* Realtek USB codecs (ALC40xx, incl. the ASUS/MSI onboard ones) are HDA codecs
 * behind a USB bridge. Windows leaves "manual mode" enabled, which silences the
 * analog outputs until it is cleared; the function group also needs powering up
 * and the output pins enabling. Linux does this with vendor requests carrying
 * HDA verbs (bRequest 62, wValue 0x38, big-endian verb). Harmless if unsupported. */
static void ua_realtek_hda_set(usb_dev_t *d, uint32_t verb) {
    uint8_t b[4] = { (uint8_t)(verb >> 24), (uint8_t)(verb >> 16), (uint8_t)(verb >> 8), (uint8_t)verb };
    usb_control(d, 0x40, 62, 0x0038, 0, b, 4);
}
static void ua_realtek_quirk(usb_dev_t *d) {
    if (d->vendor != 0x0BDA && d->vendor != 0x0DB0 && d->vendor != 0x0B05) return;
    usb_control(d, 0x40, 72, 0, 0, NULL, 0);                       /* MANUAL_MODE off */
    ua_realtek_hda_set(d, (1u << 20) | (0x701u << 8) | 0);         /* AFG 1: power D0 */
    ua_realtek_hda_set(d, (0x21u << 20) | (0x707u << 8) | 0x40);   /* HP out pin: OUT enable */
    ua_realtek_hda_set(d, (0x1Au << 20) | (0x707u << 8) | 0x40);   /* line1 pin: OUT enable */
    klog("usb-audio: Realtek codec enable (manual mode off, power D0, pins out)");
}
/* Sound-panel tickbox: set/clear the codec's "manual mode". Off is normal audio;
 * clearing it also re-applies the enable sequence. */
void usb_audio_realtek_manual(bool on) {
    if (!ua.dev) return;
    usb_control(ua.dev, 0x40, 72, on ? 1 : 0, 0, NULL, 0);
    if (!on) ua_realtek_quirk(ua.dev);
    klog("usb-audio: Realtek manual mode %s", on ? "on" : "off");
}

/* Start the stream in the alternate setting nearest to rate/bits: select it,
 * set its rate, unmute the path and open the endpoint. */
static void ua_feed(void);
static bool ua_open(usb_hcd_t *h, usb_dev_t *tmpl, const uint8_t *cfg, int len, int want_r, int want_b)
{
    int addr = tmpl->addr, speed = tmpl->speed;
    uac_fmt_t f;
    if (!uac_parse_format(cfg, len, want_r, want_b, &f)) {
        if (f.ac >= 0) UA_FAIL("%04x:%04x: no playback stream in the configuration", tmpl->vendor, tmpl->product);
        else klog("usb-audio: %04x:%04x: no playback stream in the configuration", tmpl->vendor, tmpl->product);
        usb_diag("audio %04x:%04x: no playback stream", tmpl->vendor, tmpl->product);
        return false;
    }
    if (f.version == UAC_VER_3) {
        UA_FAIL("%04x:%04x: USB Audio class 3.0 is not supported", tmpl->vendor, tmpl->product);
        usb_diag("audio %04x:%04x: USB Audio class 3.0 is not supported", tmpl->vendor, tmpl->product);
        return false;
    }
    int ac = f.ac, stream = f.stream, alt = f.alt, ep = f.ep, maxpkt = f.maxpkt;
    int interval = f.interval, rate = f.rate, ch = f.channels, fb = f.frame_bytes;
    if (f.assumed)
        klog("usb-audio: %04x:%04x: format not readable, assuming stereo 16-bit",
             tmpl->vendor, tmpl->product);
    if (ch < 1 || ch > 8 || fb < 1 || fb > 4) {
        UA_FAIL("%d channels of %d bytes is not a format the mixer has", ch, fb);
        usb_diag("audio %04x:%04x: %dch %dB", tmpl->vendor, tmpl->product, ch, fb);
        return false;
    }
    if (f.class2) {                                     /* class 2: set the clock source */
        int r2 = ua_uac2_rate(tmpl, &f, want_r);
        if (r2) rate = r2;
        else {
            /* the clock answered neither SET_CUR nor GET_CUR: use the requested
             * rate (48 kHz by default) rather than leave the device unused */
            int fb = want_r;
            if (fb < 8000 || fb > 96000) fb = 48000;
            klog("usb-audio: clock source %d did not answer; assuming %d Hz", f.clock, fb);
            usb_diag("audio %04x:%04x: clock %d silent", tmpl->vendor, tmpl->product, f.clock);
            rate = fb;
        }
    }
    if (rate < 8000 || rate > 96000) {
        UA_FAIL("%d Hz is not a rate the mixer has", rate);
        return false;
    }
    bool class2 = f.class2;
    memset(&ua, 0, sizeof ua);
    ua.version = f.version; ua.vfrom = f.vfrom;
    ua.clock = f.clock; ua.binterval = interval;
    ua.dev = tmpl;                                      /* kept even if this attempt fails, to retry */
    ua.hi_speed = speed >= 3;
    /* The controller schedules periodic transfers in microframes: a full-speed
     * packet is one per millisecond, which is 8 of them. */
    ua.interval_exp = ua.hi_speed ? (interval > 0 ? interval - 1 : 0) : 3;
    if (ua.interval_exp > 4) ua.interval_exp = 4;       /* no audio endpoint asks for over 2 ms */
    ua.maxpkt = maxpkt > 0 && maxpkt <= UA_MAXPKT ? maxpkt : UA_MAXPKT;
    ua.rate = rate; ua.channels = ch; ua.frame_bytes = ch * fb;
    ua.sample_bytes = fb; ua.pcm8 = f.pcm8; ua.class2 = class2;
    ua.bits = f.bits >= 8 && f.bits <= fb * 8 ? f.bits : fb * 8;
    ua_packet_size();
    int maxframes = ua.max_frames;
    int capacity = ua.hi_speed ? ua.maxpkt * ua.si : ua.maxpkt;
    if (maxframes * ua.frame_bytes > capacity || maxframes > UA_MAXFRAMES) {
        UA_FAIL("%d-byte packets do not fit a %d-byte endpoint over %d us",
             maxframes * ua.frame_bytes, capacity, ua.si * 125);
        return false;
    }

    usb_dev_t *d = tmpl;
    ua.slot_size = (MAX(ua.maxpkt, ua.esit) + 7) & ~7;
    ua.slots = kmalloc((size_t)UA_PKTS * ua.slot_size);
    if (!ua.slots) { UA_FAIL("no memory for the stream buffers"); return false; }
    d->cls = 1; d->subcls = 1; d->iface = ac; d->kind = USB_KIND_AUDIO;

    /* The streaming interface starts at alternate setting 0 (no bandwidth); the
     * one with the format has to be selected before the endpoint exists. */
    if (usb_control(d, 0x01, 11, (uint16_t)alt, (uint16_t)stream, NULL, 0) < 0) {
        UA_FAIL("the streaming interface would not start");
        kfree(ua.slots); ua.slots = NULL;
        return false;
    }
    if (!class2) ua_ep_rate(d, ep, stream, rate);
    ua_realtek_quirk(d);
    /* A device can enumerate with its feature units muted or at their minimum
     * gain: unmute the playback path and set it to 0 dB before sending audio. */
    uac_fu_t fu[16];
    int nfu = uac_feature_units(cfg, len, f.link, class2, fu, 16);
    for (int i = 0; i < nfu; i++) ua_fu_program(d, ac, class2, &fu[i]);
    if (nfu) klog("usb-audio: set %d feature unit control(s) to 0 dB and unmuted", nfu);
    /* Safety net for codecs whose output unit the topology walk misses: unmute
     * and set 0 dB on every class-1 feature unit, master and channels. */
    if (!class2) {
        int i = 0;
        while (i + 2 <= len && cfg[i] >= 2 && i + cfg[i] <= len) {
            const uint8_t *p = cfg + i;
            if (p[1] == 0x24 && p[2] == 6 && p[0] >= 7) {
                int unit = p[3], cs = p[5] ? p[5] : 1, nch = (p[0] - 7) / cs;
                uint16_t idx = (uint16_t)(ac | (unit << 8));
                for (int c = 0; c <= nch && c < 8; c++) {
                    uint8_t z = 0; usb_control(d, 0x21, 0x01, (uint16_t)(0x0100 | c), idx, &z, 1);
                    uint8_t v[2] = { 0, 0 }; usb_control(d, 0x21, 0x01, (uint16_t)(0x0200 | c), idx, v, 2);
                }
            }
            i += p[0];
        }
    }
    if (h->iso_open(h, addr, ep, ua.maxpkt, ua.interval_exp, ua.esit) < 0) {
        UA_FAIL("the isochronous endpoint would not open");
        kfree(ua.slots); ua.slots = NULL;
        return false;
    }
    ua_why[0] = 0;
    ua.dev = d;
    ua.stream_if = stream;
    ua.alt = alt;
    ua.ep = ep;
    ua.started = true;
    char name[80];
    ua_name(name, sizeof name);
    klog("usb-audio: %s, %d-bit, alternate setting %d at address %d, %d bytes every %d us", name,
         ua.bits, alt, addr, ua.esit, ua.si * 125);
    audio_usb_ready(rate, name);
    if (audio_usb_active()) ua_feed();               /* packets queued before the first interval */
    return true;
}

/* Log the audio interfaces of a configuration that has an audio class but no
 * playback stream this driver can read, so a device it cannot use leaves enough
 * in the log to see why. */
static void ua_dump(const uint8_t *cfg, int len)
{
    int i = 0;
    while (i + 2 <= len && cfg[i] >= 2 && i + cfg[i] <= len) {
        const uint8_t *p = cfg + i;
        if (p[1] == 4 && p[0] >= 9)
            klog("usb-audio: interface %d alt %d: class %d/%d/%d, %d endpoint(s)",
                 p[2], p[3], p[5], p[6], p[7], p[4]);
        else if (p[1] == 5 && p[0] >= 7)
            klog("usb-audio:   endpoint 0x%02x, attributes 0x%02x, %d bytes every %d",
                 p[2], p[3], p[4] | (p[5] << 8), p[6]);
        else if (p[1] == 0x24 && p[0] >= 3)
            klog("usb-audio:   class-specific subtype %d, %d bytes", p[2], p[0]);
        i += p[0];
    }
}

/* Does the configuration have any interface of the audio class, even one whose
 * subclass or descriptors this driver cannot use? */
static bool ua_audio_class(const uint8_t *cfg, int len)
{
    int i = 0;
    while (i + 2 <= len && cfg[i] >= 2 && i + cfg[i] <= len) {
        const uint8_t *p = cfg + i;
        if (p[1] == 4 && p[0] >= 9 && p[5] == 1) return true;
        i += p[0];
    }
    return false;
}

/* One audio descriptor as a line of text, shared by the boot log and sndinfo. */
static int ua_desc_line(const uint8_t *p, char *out, int cap)
{
    static const char digits[] = "0123456789abcdef";
    if (p[1] == 4)
        return snprintf(out, cap, "interface %d alt %d: class %d/%d/%d, %d endpoint(s)",
                        p[2], p[3], p[5], p[6], p[7], p[4]);
    if (p[1] != 0x24 && p[1] != 0x25 && p[1] != 5) return 0;
    char hex[3 * 16 + 1];
    int n = p[0] > 16 ? 16 : p[0], k;
    for (k = 0; k < n; k++) {
        hex[3 * k] = digits[p[k] >> 4];
        hex[3 * k + 1] = digits[p[k] & 15];
        hex[3 * k + 2] = ' ';
    }
    hex[3 * n] = 0;
    if (p[1] == 5) return snprintf(out, cap, "  endpoint: %s", hex);
    if (p[1] == 0x25) return snprintf(out, cap, "  endpoint subtype %d: %s", p[2], hex);
    return snprintf(out, cap, "  subtype %d: %s", p[2], hex);
}

/* The audio interfaces of a configuration with their class-specific descriptors
 * and endpoints in hex, so a device that ends up on its compatibility stream can
 * be read off the log: which streaming interfaces exist, what format each one
 * advertises and which endpoint carries the data. */
static void ua_ifaces(const uint8_t *cfg, int len)
{
    int i = 0, audio = 0;
    while (i + 2 <= len && cfg[i] >= 2 && i + cfg[i] <= len) {
        const uint8_t *p = cfg + i;
        if (p[1] == 4 && p[0] >= 9) audio = p[5] == 1;
        if (audio) {
            char line[128];
            if (ua_desc_line(p, line, sizeof line) > 0) klog("usb-audio: %s", line);
        }
        i += p[0];
    }
}

/* The same walk, appended to a buffer for sndinfo. */
static int ua_ifaces_text(const uint8_t *cfg, int len, char *buf, int cap)
{
    int i = 0, audio = 0, off = 0;
    while (i + 2 <= len && cfg[i] >= 2 && i + cfg[i] <= len) {
        const uint8_t *p = cfg + i;
        if (p[1] == 4 && p[0] >= 9) audio = p[5] == 1;
        if (audio && off + 1 < cap) {
            char line[128];
            int n = ua_desc_line(p, line, sizeof line);
            if (n > 0) {
                if (n > cap - off - 1) n = cap - off - 1;
                memcpy(buf + off, line, (size_t)n);
                off += n;
                buf[off++] = '\n';
            }
        }
        i += p[0];
    }
    if (off < cap) buf[off] = 0;
    return off;
}

static void ua_dev_name(char *out, int cap, const uac_fmt_t *f, int cfg_ver,
                        uint16_t vid, uint16_t pid)
{
    if (f && f->version)
        snprintf(out, cap, "USB Audio %s via %s (%04x:%04x)",
                 uac_version_name(f->version), uac_version_source_name(f->vfrom), vid, pid);
    else if (cfg_ver != UAC_VER_NONE)
        snprintf(out, cap, "USB Audio %s (%04x:%04x)", uac_version_name(cfg_ver), vid, pid);
    else
        snprintf(out, cap, "USB Audio (%04x:%04x)", vid, pid);
}

bool usb_audio_attach(usb_hcd_t *h, usb_dev_t *tmpl, const uint8_t *cfg, int len)
{
    int cfg_ver = uac_version(cfg, len);
    bool audio_class = ua_audio_class(cfg, len);
    /* A device with no audio interface is never classified as USB audio: when
     * one USB audio stream is already playing, every later keyboard, hub,
     * storage device or composite device must still reach its own driver. */
    if (cfg_ver == UAC_VER_NONE && !audio_class) return false;
    if (cfg_ver != UAC_VER_NONE) ua_ifaces(cfg, len);
    uac_fmt_t f;
    bool playable = uac_parse_format(cfg, len, want_rate, want_bits, &f);
    if (ua.started) {                                   /* one active USB output; list real audio only */
        tmpl->kind = USB_KIND_AUDIO;
        tmpl->audio_ok = false;
        tmpl->audio_state = playable ? USB_AUDIO_BUSY : USB_AUDIO_NO_STREAM;
        ua_dev_name(tmpl->name, sizeof tmpl->name, playable ? &f : NULL, cfg_ver,
                    tmpl->vendor, tmpl->product);
        snprintf(tmpl->audio_why, sizeof tmpl->audio_why, "%s",
                 playable ? "another USB audio device is already in use"
                          : "no playback stream this driver can read");
        return true;
    }
    if (!playable) {                                    /* no playback stream */
        if (cfg_ver != UAC_VER_NONE)
            klog("usb-audio: %04x:%04x: USB Audio class %d with no readable playback stream",
                 tmpl->vendor, tmpl->product, cfg_ver);
        else
            klog("usb-audio: %04x:%04x: audio-class interface with no readable playback stream",
                 tmpl->vendor, tmpl->product);
        ua_dump(cfg, len);
        /* List it anyway: the Sound page shows the device and the reason, and a
         * rescan or a retry gives it another chance if the parser learns more. */
        tmpl->kind = USB_KIND_AUDIO;
        tmpl->cls = 1; tmpl->subcls = 1; tmpl->iface = 0;
        tmpl->audio_state = USB_AUDIO_NO_STREAM;
        ua_dev_name(tmpl->name, sizeof tmpl->name, NULL, cfg_ver, tmpl->vendor, tmpl->product);
        kfree(ua_cfg);
        ua_cfg = kmalloc((size_t)len);
        ua_cfg_len = ua_cfg ? len : 0;
        if (ua_cfg) memcpy(ua_cfg, cfg, (size_t)len);
        if (cfg_ver != UAC_VER_NONE)
            snprintf(ua_idle_name, sizeof ua_idle_name, "USB Audio %s (not playing)", uac_version_name(cfg_ver));
        else
            snprintf(ua_idle_name, sizeof ua_idle_name, "USB Audio (not playing)");
        UA_FAIL("no playback stream this driver can read");
        tmpl->audio_ok = false;
        strlcpy(tmpl->audio_why, ua_why, sizeof tmpl->audio_why);
        ua.dev = tmpl; ua.started = false;
        audio_usb_seen(ua_idle_name);
        return true;
    }
    tmpl->kind = USB_KIND_AUDIO;
    tmpl->audio_ok = false;
    tmpl->audio_state = USB_AUDIO_FAILED;
    /* Keep the configuration: a device that cannot start now is listed, and is
     * started again when the Sound page asks for it or on Scan again. */
    kfree(ua_cfg);
    ua_cfg = kmalloc((size_t)len);
    ua_cfg_len = ua_cfg ? len : 0;
    if (ua_cfg) memcpy(ua_cfg, cfg, (size_t)len);
    ua_dev_name(tmpl->name, sizeof tmpl->name, &f, cfg_ver, tmpl->vendor, tmpl->product);
    snprintf(ua_idle_name, sizeof ua_idle_name, "USB Audio %s via %s (not playing)",
             ua_ver_name(f.version), ua_ver_from(f.vfrom));
    if (!h->iso_open || !h->iso_send || !h->iso_done)
        UA_FAIL("this controller cannot play isochronous audio yet (USB audio needs an xHCI port)");
    else if (ua_open(h, tmpl, cfg, len, want_rate, want_bits)) {
        tmpl->audio_ok = true;
        tmpl->audio_state = USB_AUDIO_OK;
        tmpl->audio_why[0] = 0;
        return true;
    }
    ua.dev = tmpl; ua.started = false;
    tmpl->audio_ok = false;
    tmpl->audio_state = USB_AUDIO_FAILED;
    strlcpy(tmpl->audio_why, ua_why, sizeof tmpl->audio_why);
    audio_usb_seen(ua_idle_name);
    klog("usb-audio: %04x:%04x is in the list but not playing: %s", tmpl->vendor, tmpl->product, ua_why);
    return true;                                        /* still an audio device: keep it */
}

static void ua_stop(void)
{
    ua.started = false;
    kfree(ua.slots);
    ua.slots = NULL;
    ua.queued = 0;
    memset(ua.used, 0, sizeof ua.used);
    memset(ua.trb, 0, sizeof ua.trb);
}

void usb_audio_detach(usb_dev_t *d)
{
    if (d) { d->audio_ok = false; d->audio_state = USB_AUDIO_NONE; d->audio_why[0] = 0; }
    if (ua.dev != d) return;
    bool was = ua.started;
    ua_stop();
    ua.dev = NULL;
    ua.said = false;
    ua_why[0] = 0;
    ua_idle_name[0] = 0;
    kfree(ua_cfg); ua_cfg = NULL; ua_cfg_len = 0;
    audio_usb_gone();
    if (was) klog("usb-audio: the device is gone");
}

/* Reap the packets the controller has finished with. */
static void ua_reap(void)
{
    for (int i = 0; i < UA_PKTS; i++) {
        if (!ua.trb[i]) continue;
        int r = ua.dev->hcd->iso_done(ua.dev->hcd, ua.dev->addr, ua.ep, ua.trb[i]);
        if (r == 0) continue;
        ua.trb[i] = 0;
        ua.used[i] = false;
        if (ua.queued > 0) ua.queued--;
        if (r < 0) { ua.errors++; if (-r < 64) ua.errcode[-r]++; }
        else ua.played++;
    }
}

/* The Sound page asked for another format: let the queued packets play out,
 * take the stream down to alternate setting 0, and start it again in the
 * alternate setting nearest to the new format. Runs in the USB task, the only
 * one that talks to the controller. */
static void ua_reformat(void)
{
    usb_dev_t *d = ua.dev;
    if (!d || !ua_cfg) return;
    usb_hcd_t *h = d->hcd;
    if (!ua.started) {                                  /* a device that could not start: try again */
        if (!ua_open(h, d, ua_cfg, ua_cfg_len, want_rate, want_bits)) {
            ua.dev = d; ua.started = false;
            d->audio_ok = false; d->audio_state = USB_AUDIO_FAILED;
            strlcpy(d->audio_why, ua_why, sizeof d->audio_why);
            audio_usb_seen(ua_idle_name);
            klog("usb-audio: %04x:%04x still cannot start: %s", d->vendor, d->product, ua_why);
        } else {
            d->audio_ok = true; d->audio_state = USB_AUDIO_OK; d->audio_why[0] = 0;
        }
        return;
    }
    for (int t = 0; t < 40 && ua.queued > 0; t++) { ua_reap(); task_sleep(1); }
    int stream = ua.stream_if, old_rate = ua.rate, old_bits = ua.bits;
    ua_stop();
    usb_control(d, 0x01, 11, 0, (uint16_t)stream, NULL, 0);    /* alternate setting 0: no bandwidth */
    if (ua_open(h, d, ua_cfg, ua_cfg_len, want_rate, want_bits)) {
        d->audio_ok = true; d->audio_state = USB_AUDIO_OK; d->audio_why[0] = 0;
        return;
    }
    klog("usb-audio: %d Hz %d-bit did not start; back to %d Hz %d-bit", want_rate, want_bits, old_rate, old_bits);
    if (ua_open(h, d, ua_cfg, ua_cfg_len, old_rate, old_bits)) {
        d->audio_ok = true; d->audio_state = USB_AUDIO_OK; d->audio_why[0] = 0;
        return;
    }
    if (ua_open(h, d, ua_cfg, ua_cfg_len, 48000, 16)) {
        d->audio_ok = true; d->audio_state = USB_AUDIO_OK; d->audio_why[0] = 0;
        return;
    }
    ua.dev = d;                                   /* keep it listed, and retryable */
    UA_FAIL("the stream would not start again");
    d->audio_ok = false; d->audio_state = USB_AUDIO_FAILED;
    strlcpy(d->audio_why, ua_why, sizeof d->audio_why);
    audio_usb_gone();                             /* back to the card that was playing */
    audio_usb_seen(ua_idle_name);
}

/* One sample, written at the stream's sample size (little endian, the
 * significant bits at the top; 8-bit is signed PCM or unsigned PCM8). */
static void ua_put(uint8_t *d, int16_t s)
{
    switch (ua.sample_bytes) {
    case 1: d[0] = (uint8_t)((s >> 8) + (ua.pcm8 ? 128 : 0)); break;
    case 3: d[0] = 0; d[1] = (uint8_t)s; d[2] = (uint8_t)(s >> 8); break;
    case 4: d[0] = d[1] = 0; d[2] = (uint8_t)s; d[3] = (uint8_t)(s >> 8); break;
    default: d[0] = (uint8_t)s; d[1] = (uint8_t)(s >> 8); break;
    }
}
/* The mixer's 16-bit stereo samples, laid out as the stream wants: a stereo
 * stream is copied, a mono one gets the two channels mixed, and a wider one (a
 * soundbar, a 5.1 output) puts left and right in the first two channels and
 * silence in the rest. */
static void ua_pack(uint8_t *dst, const int16_t *src, int frames)
{
    if (ua.channels == 2 && ua.sample_bytes == 2) {
        memcpy(dst, src, (size_t)frames * 4);
        return;
    }
    if (ua.channels == 1) {
        for (int f = 0; f < frames; f++)
            ua_put(dst + (size_t)f * ua.sample_bytes, (int16_t)(((int)src[f * 2] + src[f * 2 + 1]) / 2));
        return;
    }
    for (int f = 0; f < frames; f++)
        for (int c = 0; c < ua.channels; c++)
            ua_put(dst + ((size_t)f * ua.channels + c) * ua.sample_bytes, c < 2 ? src[f * 2 + c] : 0);
}

/* Top the queue up to `want` packets, pulling each packet's frames from the
 * mixer. Called every couple of milliseconds so the mixer is drawn from in
 * small regular amounts rather than one big lump per USB task tick. */
static void ua_feed(void)
{
    /* Keep more audio queued than one poll interval: a high-speed stream at
     * bInterval 1 sends a packet every 125 us. Aim for ~12 ms, 20 ms full speed. */
    int want = ua.hi_speed ? 96 / ua.si : 20;
    if (want < 8) want = 8;
    if (want > UA_PKTS - 8) want = UA_PKTS - 8;
    static int16_t pcm[UA_MAXFRAMES * 2];
    while (ua.queued < want) {
        int slot = -1;
        for (int i = 0; i < UA_PKTS; i++) if (!ua.used[i]) { slot = i; break; }
        if (slot < 0) break;
        uint8_t *pkt = ua.slots + (size_t)slot * ua.slot_size;
        ua.acc += ua.rate * ua.si;                      /* frames*8/1000, kept as a remainder */
        int frames = ua.acc / 8000;
        ua.acc %= 8000;
        if (frames > UA_MAXFRAMES) frames = UA_MAXFRAMES;
        int bytes = frames * ua.frame_bytes;
        audio_usb_pull(pcm, frames);
        if (!ua.heard) {
            for (int k = 0; k < frames * 2; k++)
                if (pcm[k]) { ua.heard = true; klog("usb-audio: sound is flowing"); break; }
        }
        ua_pack(pkt, pcm, frames);
        uint64_t trb = ua.dev->hcd->iso_send(ua.dev->hcd, ua.dev->addr, ua.ep, pkt, bytes);
        if (!trb) { ua.errors++; break; }
        ua.trb[slot] = trb;
        ua.used[slot] = true;
        ua.queued++;
    }
}

/* Keep the stream fed: reap what the controller has sent, then fill the queue
 * with the next packets from the mixer. */
void usb_audio_poll(void)
{
    if (want_new) { want_new = false; if (ua.dev) ua_reformat(); }
    if (!ua.started || !ua.dev) return;
    /* Nothing is playing (or another card is the output): let the queue drain
     * and leave the endpoint idle instead of feeding silence forever. */
    if (ua.queued) ua_reap();                        /* collect finished packets */
    if (!audio_usb_active()) return;
    /* Do not try to refill a stream whose packets are never coming back: the
     * controller has stopped playing it, so feeding more only churns memory. */
    if (ua.queued >= UA_PKTS - 8) return;
    ua_feed();
    if (!ua.said && ua.played >= 100) {
        ua.said = true;
        klog("usb-audio: streaming (%u packets sent, %u errors)", ua.played, ua.errors);
    }
    if (!ua.said && ua.errors >= 10) {
        ua.said = true;
        klog("usb-audio: the isochronous stream is failing (%u errors, %u sent)", ua.errors, ua.played);
    }
}

bool usb_audio_present(void) { return ua.started && ua.dev; }
bool usb_audio_playing(void) { return ua.started && ua.dev && audio_usb_active(); }
/* A USB audio device was seen at all (playing or just listed), so sndinfo can
 * dump its configuration even when another card is the selected output. */
bool usb_audio_any(void) { return ua.dev != NULL || ua_cfg != NULL; }

void usb_audio_set_format(int rate, int bits)
{
    bool changed = rate != want_rate || bits != want_bits;
    want_rate = rate; want_bits = bits;
    if (ua.dev && ua_cfg && (changed || (ua.started && (ua.rate != rate || ua.bits != bits))))
        want_new = true;
}
bool usb_audio_format(int *rate, int *bits)
{
    if (!ua.started) return false;
    if (rate) *rate = ua.rate;
    if (bits) *bits = ua.bits;
    return true;
}
bool usb_audio_format_pending(void) { return want_new; }
const char *usb_audio_problem(void) { return ua.started ? "" : ua_why; }
void usb_audio_retry(void) { if (ua.dev && ua_cfg) want_new = true; }

/* The playing alternate setting's data endpoint: its synchronization type and
 * whether a feedback endpoint accompanies it. An asynchronous endpoint tells the
 * host how many samples to send next; ignoring that makes the pitch wander. */
static int ua_play_ep_text(const uint8_t *cfg, int len, char *buf, int cap)
{
    int i = 0, in_play = 0, data = 0, attr = 0, fb = 0;
    while (i + 2 <= len && cfg[i] >= 2 && i + cfg[i] <= len) {
        const uint8_t *p = cfg + i;
        if (p[1] == 4 && p[0] >= 9)
            in_play = p[5] == 1 && p[6] == 2 && p[2] == ua.stream_if && p[3] == ua.alt;
        else if (in_play && p[1] == 5 && p[0] >= 7) {
            if ((p[3] & 0x30) == 0x10) fb = p[2];              /* usage type: feedback */
            else if ((p[2] & 0x80) == 0) { data = p[2]; attr = p[3]; }
        }
        i += p[0];
    }
    if (!data || cap <= 0) return 0;
    const char *sync = (attr & 0x0C) == 0x04 ? "asynchronous"
                     : (attr & 0x0C) == 0x08 ? "adaptive"
                     : (attr & 0x0C) == 0x0C ? "synchronous" : "unsynced";
    if (fb)
        return snprintf(buf, cap, "USB audio: data ep 0x%02x attr 0x%02x (%s), feedback ep 0x%02x\n",
                        data, attr, sync, fb);
    return snprintf(buf, cap, "USB audio: data ep 0x%02x attr 0x%02x (%s), no feedback endpoint\n",
                    data, attr, sync);
}

void usb_audio_diag(char *buf, int cap)
{
    if (cap <= 0) return;
    int off;
    if (!ua.started)
        off = snprintf(buf, cap, "USB audio: no stream%s%s\n", ua_why[0] ? ": " : "", ua_why);
    else
        off = snprintf(buf, cap, "USB audio: class %s via %s, %d Hz %d-bit (alternate setting %d), %u packets/s expected, %u sent, %u errors, %d queued, %d bytes each\n",
                 ua_ver_name(ua.version), ua_ver_from(ua.vfrom), ua.rate, ua.bits, ua.alt,
                 ua.si ? (unsigned)(ua.hi_speed ? 8000 / ua.si : 1000) : 0,
                 ua.played, ua.errors, ua.queued, ua.pkt_bytes);
    if (off < 0) off = 0;
    if (off >= cap) off = cap - 1;
    /* Which controller and what link speed: a dual-speed device offers class 1
     * at full speed and class 2 at high speed, so this says which it negotiated. */
    if (ua.dev && ua.dev->hcd && off + 1 < cap) {
        int sp = ua.dev->speed;
        off += snprintf(buf + off, cap - off, "USB audio: on %s, link speed %s (code %d)\n",
                        ua.dev->hcd->name,
                        sp >= 4 ? "SuperSpeed" : sp == 3 ? "high" : sp == 2 ? "low" : "full", sp);
        if (off >= cap) off = cap - 1;
    }
    /* The packet cadence: a buzz is usually the endpoint's service interval or
     * packet size not matching what the device expects at this rate. */
    if (ua.started && off + 1 < cap) {
        off += snprintf(buf + off, cap - off,
                        "USB audio: endpoint 0x%02x, maxpkt %d, bInterval %d -> %d us, %d frames/packet (%d bytes); clock %d, rate %d Hz\n",
                        ua.ep, ua.maxpkt, ua.binterval, ua.si * 125, ua.pkt_frames, ua.pkt_bytes, ua.clock, ua.rate);
        if (off >= cap) off = cap - 1;
        if (ua_cfg && ua_cfg_len > 0) {
            off += ua_play_ep_text(ua_cfg, ua_cfg_len, buf + off, cap - off);
            if (off >= cap) off = cap - 1;
        }
    }
    /* Which completion codes the failed packets returned: missed service, ring
     * underrun, short packet, ... each points at a different cause of clicks. */
    if (ua.errors && off + 1 < cap) {
        off += snprintf(buf + off, cap - off, "USB audio: completion codes:");
        for (int c = 0; c < 64 && off + 24 < cap; c++)
            if (ua.errcode[c]) off += snprintf(buf + off, cap - off, " %d x%u", c, (unsigned)ua.errcode[c]);
        off += snprintf(buf + off, cap - off, "\n");
        if (off >= cap) off = cap - 1;
    }
    /* The configuration the parser actually read, with every audio interface and
     * its descriptors, so a device that stays on class 1 can be diagnosed from
     * sndinfo alone. */
    if (ua_cfg && ua_cfg_len > 0 && off + 1 < cap) {
        if (ua.started)
            off += snprintf(buf + off, cap - off, "USB audio: configuration %d bytes; playing interface %d alt %d, endpoint %d\n",
                            ua_cfg_len, ua.stream_if, ua.alt, ua.ep);
        else
            off += snprintf(buf + off, cap - off, "USB audio: configuration %d bytes\n", ua_cfg_len);
        if (off >= cap) off = cap - 1;
        off += ua_ifaces_text(ua_cfg, ua_cfg_len, buf + off, cap - off);
    }
    buf[off < cap ? off : cap - 1] = 0;
}
#else
#include "usb.h"
void usb_audio_poll(void) {}
bool usb_audio_present(void) { return false; }
bool usb_audio_playing(void) { return false; }
bool usb_audio_any(void) { return false; }
void usb_audio_detach(usb_dev_t *d) { (void)d; }
void usb_audio_diag(char *buf, int cap) { if (cap > 0) buf[0] = 0; }
bool usb_audio_attach(usb_hcd_t *h, usb_dev_t *tmpl, const uint8_t *cfg, int len)
{ (void)h; (void)tmpl; (void)cfg; (void)len; return false; }
void usb_audio_set_format(int rate, int bits) { (void)rate; (void)bits; }
bool usb_audio_format(int *rate, int *bits) { (void)rate; (void)bits; return false; }
bool usb_audio_format_pending(void) { return false; }
const char *usb_audio_problem(void) { return ""; }
void usb_audio_retry(void) {}
void usb_audio_realtek_manual(bool on) { (void)on; }
#endif
