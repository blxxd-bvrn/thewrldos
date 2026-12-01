/* USB audio, class 1 and 2 playback. The audio control interface says the device is
 * an audio device; the streaming interface's alternate setting carries the
 * format (channels, sample size) and an isochronous OUT endpoint. The samples
 * come from the kernel mixer at 48 kHz; this file chops them into one packet
 * per service interval, keeps a few packets queued on the endpoint, and reaps
 * them as the controller reports them sent. A device that offers both classes
 * uses its class 2 stream. Only the format the mixer produces (stereo, 16-bit,
 * 48 kHz or 44.1 kHz) is used; a device that cannot do either is left alone. */
#ifndef WRLD_NO_USB                    /* both editions; -DWRLD_NO_USB leaves USB out */
#include "usb.h"
#include "audio.h"
#include "uac.h"

#define UA_PKTS    64                     /* packets kept in flight (8 ms at HS) */
#define UA_MAXPKT  1024

typedef struct {
    usb_dev_t *dev;                       /* the audio control interface */
    bool started;
    int stream_if, alt, ep, maxpkt, slot_size, interval_exp;
    int rate, channels, frame_bytes;
    int pkt_bytes, pkt_frames;            /* one service interval, nominal (for the log) */
    int si, acc;                          /* microframes per interval; fractional frame count */
    int hi_speed;
    uint8_t *slots;                       /* UA_PKTS * slot_size of packet data */
    bool used[UA_PKTS];
    uint64_t trb[UA_PKTS];
    int queued;
    uint32_t played, errors, starved;
    bool said, heard;
} ua_t;
static ua_t ua;

static int ua_uac2_rate(usb_dev_t *d, int ac, int clock, int wanted)
{
    uint32_t r = (uint32_t)wanted;
    if (!clock) return 0;
    /* wIndex: the audio control interface in the low byte, the clock entity in the high one */
    uint16_t idx = (uint16_t)(ac | (clock << 8));
    if (usb_control(d, 0x21, 0x01, 0x0100, idx, &r, 4) == 4) return wanted;
    uint32_t cur = 0;                                       /* not settable: use what it has */
    if (usb_control(d, 0xA1, 0x01, 0x0100, idx, &cur, 4) == 4 &&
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
        if (ok) {
            int v = 0;
            if (v < lo) v = lo;
            if (v > hi) v = hi;
            uint8_t b[2] = { (uint8_t)v, (uint8_t)(v >> 8) };
            usb_control(d, 0x21, 0x01, (uint16_t)(0x0200 | f->channel), idx, b, 2);
        }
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
    ua.pkt_bytes = ua.pkt_frames * ua.frame_bytes;
}

bool usb_audio_attach(usb_hcd_t *h, usb_dev_t *tmpl, const uint8_t *cfg, int len)
{
    if (ua.started) return false;                       /* one USB output */
    if (!h->iso_open || !h->iso_send || !h->iso_done) {
        klog("usb-audio: this controller cannot play isochronous audio yet");
        return false;
    }
    int addr = tmpl->addr, speed = tmpl->speed;
    uac_fmt_t f;
    if (!uac_parse(cfg, len, &f)) {
        klog("usb-audio: %04x:%04x: no playback stream in the configuration", tmpl->vendor, tmpl->product);
        usb_diag("audio %04x:%04x: no playback stream", tmpl->vendor, tmpl->product);
        return false;
    }
    int ac = f.ac, stream = f.stream, alt = f.alt, ep = f.ep, maxpkt = f.maxpkt;
    int interval = f.interval, rate = f.rate, ch = f.channels, fb = f.frame_bytes;
    if (f.assumed)
        klog("usb-audio: %04x:%04x: format not readable, assuming 48 kHz stereo 16-bit",
             tmpl->vendor, tmpl->product);
    if (ch != 2 || fb != 2) {
        klog("usb-audio: %d channels of %d bytes is not a format the mixer has", ch, fb);
        usb_diag("audio %04x:%04x: %dch %dB", tmpl->vendor, tmpl->product, ch, fb);
        return false;
    }
    if (f.class2) {                                     /* class 2: set the clock source */
        int r2 = ua_uac2_rate(tmpl, ac, f.clock, 48000);
        if (r2) rate = r2;
        else if (f.assumed) rate = 48000;               /* nothing to ask: use the mixer's rate */
        else {
            klog("usb-audio: the device has no clock source that takes a sample rate");
            usb_diag("audio %04x:%04x: no clock source", tmpl->vendor, tmpl->product);
            return false;
        }
    }
    if (rate != 48000 && rate != 44100) {
        klog("usb-audio: %d Hz is not a rate the mixer has", rate);
        return false;
    }
    bool class2 = f.class2;
    memset(&ua, 0, sizeof ua);
    ua.hi_speed = speed >= 3;
    /* The controller schedules periodic transfers in microframes: a full-speed
     * packet is one per millisecond, which is 8 of them. */
    ua.interval_exp = ua.hi_speed ? (interval > 0 ? interval - 1 : 0) : 3;
    if (ua.interval_exp > 4) ua.interval_exp = 4;       /* no audio endpoint asks for over 2 ms */
    ua.maxpkt = maxpkt > 0 && maxpkt <= UA_MAXPKT ? maxpkt : UA_MAXPKT;
    ua.rate = rate; ua.channels = ch; ua.frame_bytes = ch * fb;
    ua_packet_size();
    int maxframes = (ua.rate * ua.si + 7999) / 8000;    /* the longest packet */
    if (maxframes * ua.frame_bytes > ua.maxpkt) {
        klog("usb-audio: %d-byte packets do not fit a %d-byte endpoint",
             maxframes * ua.frame_bytes, ua.maxpkt);
        return false;
    }

    usb_dev_t *d = tmpl;
    ua.slot_size = (ua.maxpkt + 7) & ~7;
    ua.slots = kmalloc((size_t)UA_PKTS * ua.slot_size);
    if (!ua.slots) return false;
    d->cls = 1; d->subcls = 1; d->iface = ac; d->kind = USB_KIND_AUDIO;

    /* The streaming interface starts at alternate setting 0 (no bandwidth); the
     * one with the format has to be selected before the endpoint exists. */
    if (usb_control(d, 0x01, 11, (uint16_t)alt, (uint16_t)stream, NULL, 0) < 0) {
        klog("usb-audio: the streaming interface would not start");
        kfree(ua.slots); ua.slots = NULL;
        return false;
    }
    if (!class2) {
        uint8_t fr[3] = { (uint8_t)rate, (uint8_t)(rate >> 8), (uint8_t)(rate >> 16) };
        /* The sampling frequency control is addressed to the endpoint (Linux
         * passes just the endpoint address); a device that does not take it
         * there sometimes takes the interface number with it, or on the
         * interface itself. */
        int rr = usb_control(d, 0x22, 0x01, 0x0100, (uint16_t)ep, fr, 3);
        if (rr < 0) rr = usb_control(d, 0x22, 0x01, 0x0100, (uint16_t)(ep | (stream << 8)), fr, 3);
        if (rr < 0) rr = usb_control(d, 0x21, 0x01, 0x0100, (uint16_t)stream, fr, 3);
        if (rr < 0) klog("usb-audio: the device refused %d Hz, using what it has", rate);
    }
    /* A device can enumerate with its feature units muted or at their minimum
     * gain: unmute the playback path and set it to 0 dB before sending audio. */
    uac_fu_t fu[16];
    int nfu = uac_feature_units(cfg, len, f.link, class2, fu, 16);
    for (int i = 0; i < nfu; i++) ua_fu_program(d, ac, class2, &fu[i]);
    if (nfu) klog("usb-audio: set %d feature unit control(s) to 0 dB and unmuted", nfu);
    if (h->iso_open(h, addr, ep, ua.maxpkt, ua.interval_exp) < 0) {
        klog("usb-audio: the isochronous endpoint would not open");
        kfree(ua.slots); ua.slots = NULL;
        return false;
    }
    ua.dev = d;
    ua.stream_if = stream;
    ua.alt = alt;
    ua.ep = ep;
    ua.started = true;
    char name[64];
    /* The mixer treats this as a normal output device; say which USB Audio
     * class it negotiated, since class 2 is the high-speed path. */
    snprintf(name, sizeof name, "USB Audio %s (%s, %d Hz stereo)", class2 ? "2.0" : "1.0",
             ua.hi_speed ? "high speed" : "full speed", rate);
    klog("usb-audio: %s at address %d, %d bytes every %s", name, addr, ua.pkt_bytes,
         ua.hi_speed ? "125 us" : "ms");
    audio_usb_ready(rate, name);
    return true;
}

void usb_audio_detach(usb_dev_t *d)
{
    if (!ua.started || ua.dev != d) return;
    ua.started = false;
    ua.dev = NULL;
    kfree(ua.slots);
    ua.slots = NULL;
    ua.queued = 0;
    memset(ua.used, 0, sizeof ua.used);
    memset(ua.trb, 0, sizeof ua.trb);
    ua.said = false;
    audio_usb_gone();
    klog("usb-audio: the device is gone");
}

/* Keep the stream fed: reap what the controller has sent, then fill the queue
 * with the next packets from the mixer. */
void usb_audio_poll(void)
{
    if (!ua.started || !ua.dev) return;
    for (int i = 0; i < UA_PKTS; i++) {
        if (!ua.trb[i]) continue;
        int r = ua.dev->hcd->iso_done(ua.dev->hcd, ua.dev->addr, ua.ep, ua.trb[i]);
        if (r == 0) continue;
        ua.trb[i] = 0;
        ua.used[i] = false;
        if (ua.queued > 0) ua.queued--;
        if (r < 0) ua.errors++;
        else ua.played++;
    }
    int want = ua.hi_speed ? 60 : 20;                   /* 7.5 ms (HS) or 20 ms (FS) queued */
    while (ua.queued < want) {
        int slot = -1;
        for (int i = 0; i < UA_PKTS; i++) if (!ua.used[i]) { slot = i; break; }
        if (slot < 0) break;
        uint8_t *pkt = ua.slots + (size_t)slot * ua.slot_size;
        ua.acc += ua.rate * ua.si;                      /* frames*8/1000, kept as a remainder */
        int frames = ua.acc / 8000;
        ua.acc %= 8000;
        int bytes = frames * ua.frame_bytes;
        audio_usb_pull((int16_t *)pkt, frames);
        if (!ua.heard) {
            for (int k = 0; k < bytes; k++)
                if (pkt[k]) { ua.heard = true; klog("usb-audio: sound is flowing"); break; }
        }
        uint64_t trb = ua.dev->hcd->iso_send(ua.dev->hcd, ua.dev->addr, ua.ep, pkt, bytes);
        if (!trb) { ua.errors++; break; }
        ua.trb[slot] = trb;
        ua.used[slot] = true;
        ua.queued++;
    }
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

void usb_audio_diag(char *buf, int cap)
{
    if (!ua.started) { snprintf(buf, cap, "USB audio: no stream\n"); return; }
    snprintf(buf, cap, "USB audio: %u packets/s expected, %u sent, %u errors, %d queued, %d bytes each\n",
             ua.si ? (unsigned)(ua.hi_speed ? 8000 / ua.si : 1000) : 0, ua.played, ua.errors, ua.queued, ua.pkt_bytes);
}
#else
#include "usb.h"
void usb_audio_poll(void) {}
bool usb_audio_present(void) { return false; }
void usb_audio_detach(usb_dev_t *d) { (void)d; }
void usb_audio_diag(char *buf, int cap) { if (cap > 0) buf[0] = 0; }
bool usb_audio_attach(usb_hcd_t *h, usb_dev_t *tmpl, const uint8_t *cfg, int len)
{ (void)h; (void)tmpl; (void)cfg; (void)len; return false; }
#endif
