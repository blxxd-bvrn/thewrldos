/* Sound: Intel High Definition Audio and AC'97 drivers, a small software mixer
 * and a WAV loader. Output is always 48 kHz, 16-bit stereo. A ring of DMA
 * buffers is kept filled ~170 ms ahead of the hardware from the timer
 * interrupt, so a busy desktop (or a slow VM) cannot starve it.
 *   - Intel High Definition Audio (any vendor's controller): QEMU (intel-hda,
 *     ich9-intel-hda), VirtualBox (default), VMware, real PCs
 *   - AC'97 with the Intel ICH bus master: Intel, nVidia nForce, AMD, SiS;
 *     QEMU (AC97), VirtualBox (ICH AC97)
 *   - Ensoniq AudioPCI ES1370 (QEMU es1370) and ES1371/ES1373/CT5880
 *     (VMware's "Ensoniq AudioPCI")
 *   - Creative Sound Blaster 16 (ISA, 16-bit auto-init DMA): QEMU (sb16),
 *     VirtualBox (SoundBlaster 16)
 *   - USB audio class 1 and 2 playback, paced by the device's packets
 * When no audio controller is on the bus (only a USB headset is present) the
 * mixer also exposes a software HDA controller whose stream feeds the USB
 * packets.
 * The output rate is 48 kHz, or 44.1 kHz on cards that cannot do 48. */
#include "kernel.h"
#include "devmgr.h"
#include "audio.h"
#include "usb.h"
#include "virtio.h"
#include "hda_verbs.h"
#include "hda_route.h"

static uint32_t out_rate = 48000;            /* the mixer's (and the card's) sample rate */
#define RATE out_rate
#define NBUF 32
#define BUFFRAMES 512                     /* 10.7 ms per buffer */
#define BUFBYTES (BUFFRAMES * 4)
/* HD Audio can play the ring at another sample size (the Sound page's default
 * format): 1 byte (8-bit, unsigned), 2, or 4 (20/24-bit in a 32-bit container,
 * the significant bits at the top). Every other card keeps 16-bit, so HBUF is
 * BUFBYTES for them. */
static int ring_bps = 2;
#define HBUF (BUFFRAMES * 2 * ring_bps)
#define RING_ALLOC (NBUF * BUFFRAMES * 8)  /* room for the widest ring */
int audio_fmt_rate = 48000, audio_fmt_bits = 16;
static char fmt_note[160];
#define LEAD 16                           /* buffers kept ahead of the hardware */
#define NVOICE 16

enum { DEV_NONE, DEV_HDA, DEV_AC97, DEV_ES1370, DEV_ES1371, DEV_SB16, DEV_USB, DEV_WSS, DEV_VIA, DEV_CMI, DEV_VIRTIO };
static int dev;
static char hda_why[96];                     /* why the HDA probe gave up (shown on the log-on screen) */
static char devname[80] = "No sound device";
static int16_t *ring;                     /* NBUF * BUFFRAMES stereo frames */
static int next_fill;
int audio_volume = 80;
bool audio_muted;

/* Playback endpoints shown by the Sound page: the card's own output pins, the
 * USB device, and (on a soft HDA controller) the virtual jacks. */
#define MAX_EP 16
#define MAX_PINS 16
#define MAX_DACS 16
static struct {
    int nid, devtype, dac;
    bool digital, eapd, unconnected, present_known, present;
} hda_pins[MAX_PINS];
static int hda_npins, hda_cad, hda_selected_pin;
static int hda_dacs[MAX_DACS], hda_ndacs, hda_afg, hda_bits = 16;   /* for a change of format */
static bool hda_digital, hda_probe_digital;
static uint32_t *hda_bdl;
static struct { char name[80]; int kind, pin, devtype; } eps[MAX_EP];
static int neps, ep_sel;
enum { EP_CARD, EP_HDA, EP_USB, EP_USB_IDLE, EP_VJACK };

typedef struct { const sound_t *s; uint32_t pos; bool active, paused; int gain; } voice_t;
static voice_t voices[NVOICE];
void audio_disable(const char *why);
static void hda_apply_pin_selection(int selected_nid);

/* ======================= Intel HDA ======================= */
static volatile uint8_t *hda;
static uint32_t *corb; static uint64_t *rirb;
static uint16_t rirb_rp;
static uint32_t sd;                       /* output stream descriptor offset */
static bool use_immediate;
static volatile uint32_t *posbuf;
static int sd_index;                      /* stream descriptor number (for the position buffer) */
#define R8(o) (*(volatile uint8_t *)(hda + (o)))
#define R16(o) (*(volatile uint16_t *)(hda + (o)))
#define R32(o) (*(volatile uint32_t *)(hda + (o)))
static void spin(uint32_t us) { for (uint32_t i = 0; i < us; i++) io_wait(); }
static bool hda_dead;                     /* neither command interface answers */
static uint32_t imm_cmd(uint32_t c, bool *ok) {
    for (int i = 0; i < 10000 && (R16(0x68) & 1); i++) spin(1);
    R32(0x60) = c; R16(0x68) = 2; R16(0x68) = 1;           /* clear "result valid", then send */
    for (int i = 0; i < 20000; i++) { if (R16(0x68) & 2) { R16(0x68) = 2; *ok = true; return R32(0x64); } spin(1); }
    *ok = false;
    return 0xFFFFFFFF;
}
static uint32_t corb_cmd(uint32_t c, bool *ok) {
    uint16_t wp = (R16(0x48) + 1) & 0xFF;
    corb[wp] = c;
    __asm__ volatile("" ::: "memory");
    R16(0x48) = wp;
    for (int i = 0; i < 20000; i++) {
        uint16_t w = R16(0x58) & 0xFF;
        if (w != rirb_rp) {
            rirb_rp = (rirb_rp + 1) & 0xFF;
            uint64_t e = rirb[rirb_rp];
            R8(0x5D) = 0x05;                                   /* ack RIRB status so the controller keeps going */
            /* Unsolicited response: not ours. Keep draining, but do not reset
             * the timeout: a codec flooding unsolicited responses (real
             * hardware jack/HDMI events) must not spin hda_init forever. */
            if ((e >> 32) & 0x10) continue;
            *ok = true;
            return (uint32_t)e;
        }
        spin(1);
    }
    *ok = false;
    return 0xFFFFFFFF;
}
static uint32_t hda_cmd_ex(int cad, int nid, uint32_t verb_payload, bool *ok_out) {
    uint32_t c = ((uint32_t)cad << 28) | ((uint32_t)nid << 20) | (verb_payload & 0xFFFFF);
    bool ok = false;
    uint32_t r;
    if (ok_out) *ok_out = false;
    if (hda_dead) return 0;
    if (!use_immediate) {
        r = corb_cmd(c, &ok);
        if (ok) { if (ok_out) *ok_out = true; return r; }
        /* some emulations (and chips) stop answering through the rings: use the immediate interface */
        klog("hda: CORB/RIRB stopped answering, switching to immediate commands");
        R8(0x4C) = 0; R8(0x5C) = 0;
        use_immediate = true;
    }
    r = imm_cmd(c, &ok);
    if (!ok) { klog("hda: the codec does not answer commands"); hda_dead = true; return 0; }
    if (ok_out) *ok_out = true;
    return r;
}
static uint32_t hda_cmd(int cad, int nid, uint32_t verb_payload) {
    return hda_cmd_ex(cad, nid, verb_payload, NULL);
}
/* Use standardized verb macros from hda_verbs.h:
 * HDA_VERB_STD(verb, payload) - standard 12+8 bit verb
 * HDA_VERB_EXT(verb, payload) - extended 4+16 bit verb
 * HDA_CMD(cad, nid, verb_payload) - full command encoding
 */
static uint32_t param(int cad, int nid, int p) { return hda_cmd(cad, nid, HDA_VERB_STD(HDA_VERB_GET_PARAMETERS, p)); }

typedef struct { uint32_t caps; uint8_t type; uint8_t nconn; uint16_t conn[32]; } widget_t;
static widget_t wg[128];
static int wstart, wcount;
static widget_t *W(int nid) { return nid >= wstart && nid < wstart + wcount ? &wg[nid - wstart] : NULL; }
static int path[16], plen;
static uint32_t afg_in_amp;                  /* the function group's default input amp caps */
static uint32_t afg_out_amp;                 /* its default output amp caps (for a stream start) */
/* `digital` picks a display-audio converter (HDMI/DP) instead of an analog one. */
static bool find_dac_kind(int cad, int nid, int depth, bool digital) {
    widget_t *w = W(nid);
    if (!w || depth > 10) return false;
    path[depth] = nid; plen = depth + 1;
    if (w->type == 0)                                     /* audio output converter */
        return ((w->caps & (1 << 9)) != 0) == digital;
    if (w->type != 2 && w->type != 3 && w->type != 4) return false;   /* only mixers, selectors, pins lead to DACs */
    for (int i = 0; i < w->nconn; i++) {
        if (find_dac_kind(cad, w->conn[i], depth + 1, digital)) {
            if (w->type != 2 && w->nconn > 1) hda_cmd(cad, nid, hda_verb_set_conn_sel(nid, i));   /* select that input */
            if (w->type == 2 && (w->caps & (1 << 1))) {                           /* mixer input amp: that input at 0 dB, unmuted */
                uint32_t ic = (w->caps & (1 << 3)) ? param(cad, nid, 0x0D) : afg_in_amp;
                int g = (ic & 0x7F) ? (ic & 0x7F) : ((ic >> 8) & 0x7F);
                hda_cmd(cad, nid, HDA_VERB_EXT(0x3, 0x7000 | (i << 8) | g));
            }
            return true;
        }
    }
    return false;
}
static bool find_dac(int cad, int nid, int depth) { return find_dac_kind(cad, nid, depth, false); }
static void amp_unmute(int cad, int nid, uint32_t afg_ampcaps) {
    widget_t *w = W(nid);
    if (!w || !(w->caps & (1 << 2))) return;              /* no output amplifier */
    uint32_t caps = (w->caps & (1 << 3)) ? param(cad, nid, 0x12) : afg_ampcaps;
    int steps = (caps >> 8) & 0x7F, offset = caps & 0x7F;
    int gain = offset ? offset : steps;                     /* 0 dB if known, else the top of the range */
    hda_cmd(cad, nid, HDA_VERB_EXT(0x3, 0xB000 | gain));           /* output amp, left + right, unmuted */
}
char hda_diag[600];
static void diag(const char *fmt, ...) {
    size_t n = strlen(hda_diag);
    va_list ap; va_start(ap, fmt);
    vsnprintf(hda_diag + n, sizeof hda_diag - n, fmt, ap);
    va_end(ap);
}
static const char *pin_kind(int devtype) { return hda_pin_kind(devtype); }

typedef struct {
    int nid, devtype, dac, rank;
    bool eapd, unconnected, present_known, present;
} pin_cand_t;

/* Collect output pins of one kind (analog or digital) with a DAC path.
 * Line-out pins are always kept even if the config default says "no physical
 * connection"; other unconnected pins are only used when nothing else exists.
 * Live jack presence is read where the pin supports it. */
static int pin_candidates(int cad, bool digital, pin_cand_t *cand, int max)
{
    int nc = 0;
    for (int pass = 0; pass < 2 && nc == 0; pass++) {
        for (int i = 0; i < wcount && nc < max; i++) {
            widget_t *w = &wg[i]; int nid = wstart + i;
            if (w->type != 4) continue;
            bool okp = false, okc = false;
            uint32_t pcaps = hda_cmd_ex(cad, nid, HDA_VERB_STD(HDA_VERB_GET_PARAMETERS, 0x0C), &okp);
            uint32_t cfg = hda_cmd_ex(cad, nid, hda_verb_get_config_default(nid), &okc);
            if (!okp || !okc || !hda_pin_is_output(pcaps) || !hda_cfg_valid(cfg)) continue;
            int devtype = hda_cfg_devtype(cfg);
            if (hda_pin_is_digital(pcaps, w->caps, devtype) != digital) continue;
            int conn = hda_cfg_connectivity(cfg);
            bool pknown = hda_pin_presence_known(pcaps, cfg), present = false;
            if (pknown) {
                if (hda_pin_presence_trigger(pcaps)) {
                    hda_cmd(cad, nid, hda_verb_set_pin_sense(nid, 0));
                    spin(200);                                   /* let the codec resample the jack */
                }
                bool oks = false;
                uint32_t sense = hda_cmd_ex(cad, nid, hda_verb_get_pin_sense(nid), &oks);
                if (oks) present = hda_pin_present(sense); else pknown = false;
            }
            bool usable = pknown ? present : (conn != 1);
            /* Line out and headphones stay listed even when unplugged: the
             * headphones jack can be used as soon as something is plugged in. */
            if (pass == 0 && !usable && devtype != 0 && devtype != 2) continue;
            plen = 0;
            if (!find_dac_kind(cad, nid, 0, digital)) continue;
            pin_cand_t *c = &cand[nc++];
            c->nid = nid; c->devtype = devtype; c->dac = path[plen - 1];
            c->eapd = (pcaps & (1u << 16)) != 0;
            c->unconnected = !usable;
            c->present_known = pknown; c->present = present;
            c->rank = hda_pin_rank(devtype, !usable, pknown, present);
        }
    }
    for (int a = 1; a < nc; a++) {
        pin_cand_t v = cand[a]; int b = a - 1;
        while (b >= 0 && (cand[b].rank > v.rank || (cand[b].rank == v.rank && cand[b].nid > v.nid))) {
            cand[b + 1] = cand[b]; b--;
        }
        cand[b + 1] = v;
    }
    return nc;
}

/* Read one audio function group's widgets and route its output pins to DACs.
 * Line-out pins always stay available; connected/present pins come first, then
 * other device types; if a codec has no reachable pin at all a synthetic Line
 * out endpoint is exposed for its first analog DAC. Returns the number of DACs
 * found (0 when this group has no output converter). */
static int route_out(int cad, int afg, int *dacs, int *pins_out, bool *digital_out)
{
    hda_npins = 0;
    hda_cad = cad;
    hda_cmd(cad, afg, hda_verb_set_power(afg, HDA_POWER_D0));                      /* power D0 */
    for (int t = 0; t < 20 && ((hda_cmd(cad, afg, hda_verb_get_power(afg)) >> 4) & 0xF) != 0; t++) sleep_ms(5);
    uint32_t afg_amp = param(cad, afg, 0x12);
    afg_out_amp = afg_amp;
    afg_in_amp = param(cad, afg, 0x0D);
    uint32_t sub = param(cad, afg, 0x04);
    wstart = (sub >> 16) & 0xFF; wcount = MIN((int)(sub & 0xFF), 128);
    for (int i = 0; i < wcount; i++) {
        int nid = wstart + i; widget_t *w = &wg[i];
        w->caps = param(cad, nid, 0x09); w->type = (w->caps >> 20) & 0xF;
        uint32_t cl = param(cad, nid, 0x0E); int n = cl & 0x7F; bool lng = cl & 0x80;
        w->nconn = 0;
        if ((w->caps & (1 << 8)) && n) {
            uint16_t raw[128]; int rn = 0, per = lng ? 2 : 4, bits = lng ? 16 : 8;
            uint32_t mask = lng ? 0xFFFFu : 0xFFu;
            if (n > 128) n = 128;
            for (int o = 0; o < n; o += per) {
                uint32_t e = hda_cmd(cad, nid, HDA_VERB_STD(HDA_VERB_GET_CONNECTION_LIST, o));
                for (int b = 0; b < per && o + b < n; b++)
                    raw[rn++] = (uint16_t)((e >> (bits * b)) & mask);
            }
            int got = hda_connlist_expand(raw, rn, lng, w->conn, 32);
            w->nconn = (uint8_t)got;
            if (got == 32 && rn > 32) diag("widget %d: connection list truncated\n", nid);
        }
        if (w->caps & (1 << 10)) hda_cmd(cad, nid, hda_verb_set_power(nid, HDA_POWER_D0));   /* widgets with power control: D0 */
    }
    int ndacs = 0, pins = 0;
    bool digital = false;
    pin_cand_t cand[32];

    int nc = pin_candidates(cad, false, cand, 32);
    for (int i = 0; i < nc && hda_npins < MAX_PINS; i++) {
        plen = 0;
        if (!find_dac(cad, cand[i].nid, 0)) continue;
        int d = path[plen - 1], k;
        for (k = 0; k < ndacs && dacs[k] != d; k++) {}
        if (k == ndacs) {
            if (ndacs >= MAX_DACS) continue;
            dacs[ndacs++] = d;
        }
        pins++;
        for (int j = 0; j < plen; j++) amp_unmute(cad, path[j], afg_amp);
        hda_cmd(cad, cand[i].nid, hda_verb_set_pin_ctrl(cand[i].nid,
                HDA_PIN_OUT_ENABLE | (cand[i].devtype == 2 ? HDA_PIN_HP_ENABLE : 0)));
        if (cand[i].eapd) hda_cmd(cad, cand[i].nid, hda_verb_set_eapd(cand[i].nid, true, false));
        diag("pin %d (%s%s%s) -> DAC %d\n", cand[i].nid, hda_pin_kind(cand[i].devtype),
             cand[i].unconnected ? ", not connected" : "",
             cand[i].present_known && !cand[i].present ? ", jack absent" : "", d);
        hda_pins[hda_npins].nid = cand[i].nid;
        hda_pins[hda_npins].devtype = cand[i].devtype;
        hda_pins[hda_npins].dac = d;
        hda_pins[hda_npins].digital = false;
        hda_pins[hda_npins].eapd = cand[i].eapd;
        hda_pins[hda_npins].unconnected = cand[i].unconnected;
        hda_pins[hda_npins].present_known = cand[i].present_known;
        hda_pins[hda_npins].present = cand[i].present;
        hda_npins++;
    }
    if (!ndacs)   /* no pin path: use the first analog DAC as a Line out endpoint */
        for (int i = 0; i < wcount; i++)
            if (wg[i].type == 0 && !(wg[i].caps & (1 << 9))) {
                dacs[ndacs++] = wstart + i;
                amp_unmute(cad, wstart + i, afg_amp);
                if (hda_npins < MAX_PINS) {
                    memset(&hda_pins[hda_npins], 0, sizeof hda_pins[hda_npins]);
                    hda_pins[hda_npins].nid = 0; hda_pins[hda_npins].devtype = 0;
                    hda_pins[hda_npins].dac = wstart + i; hda_npins++;
                }
                diag("no output pin; DAC %d listed as Line out\n", wstart + i);
                break;
            }
    /* A display-audio codec (HDMI/DP) has only digital converters and pins. Use
     * one when there is no analog output on this function group: a monitor's
     * speakers or its headphone jack are the output then. */
    if (!ndacs) {
        nc = pin_candidates(cad, true, cand, 32);
        for (int i = 0; i < nc && hda_npins < MAX_PINS; i++) {
            plen = 0;
            if (!find_dac_kind(cad, cand[i].nid, 0, true)) continue;
            int d = path[plen - 1], k;
            for (k = 0; k < ndacs && dacs[k] != d; k++) {}
            if (k == ndacs) {
                if (ndacs >= MAX_DACS) continue;
                dacs[ndacs++] = d;
            }
            pins++;
            digital = true;
            for (int j = 0; j < plen; j++) amp_unmute(cad, path[j], afg_amp);
            hda_cmd(cad, cand[i].nid, hda_verb_set_pin_ctrl(cand[i].nid, HDA_PIN_OUT_ENABLE));
            if (cand[i].eapd) hda_cmd(cad, cand[i].nid, hda_verb_set_eapd(cand[i].nid, true, false));
            diag("pin %d (%s%s) -> digital DAC %d\n", cand[i].nid, hda_pin_kind(cand[i].devtype),
                 cand[i].unconnected ? ", not connected" : "", d);
            hda_pins[hda_npins].nid = cand[i].nid;
            hda_pins[hda_npins].devtype = cand[i].devtype;
            hda_pins[hda_npins].dac = d;
            hda_pins[hda_npins].digital = true;
            hda_pins[hda_npins].eapd = cand[i].eapd;
            hda_pins[hda_npins].unconnected = cand[i].unconnected;
            hda_pins[hda_npins].present_known = cand[i].present_known;
            hda_pins[hda_npins].present = cand[i].present;
            hda_npins++;
        }
    }
    if (!ndacs)   /* a display converter with no pin */
        for (int i = 0; i < wcount; i++)
            if (wg[i].type == 0 && (wg[i].caps & (1 << 9))) {
                dacs[ndacs++] = wstart + i;
                amp_unmute(cad, wstart + i, afg_amp);
                digital = true;
                if (hda_npins < MAX_PINS) {
                    memset(&hda_pins[hda_npins], 0, sizeof hda_pins[hda_npins]);
                    hda_pins[hda_npins].nid = 0; hda_pins[hda_npins].devtype = 5;
                    hda_pins[hda_npins].dac = wstart + i; hda_pins[hda_npins].digital = true; hda_npins++;
                }
                break;
            }
    if (digital_out) *digital_out = digital;
    *pins_out = pins;
    return ndacs;
}

/* ---- display audio (HDMI/DP) ----
 * The codec builds the audio infoframe and sends it over the HDA link; the
 * GPU's display engine embeds it in the HDMI/DP signal. These are the standard
 * HDA HDMI verbs Linux uses for the same job (SET_HDMI_DIP_*, SET_DIGI_CONVERT,
 * SET_CVT_CHAN_COUNT and SET_HDMI_CHAN_SLOT). */
static void hdmi_infoframe(int cad, int pin, int channels)
{
    uint8_t ai[9];
    if (channels < 1 || channels > 8) channels = 2;
    ai[0] = 0x84; ai[1] = 0x01; ai[2] = 0x0A; ai[3] = 0;   /* header */
    ai[4] = (uint8_t)(channels - 1);                        /* CC in bits 0:2, CT = 0 */
    ai[5] = 0x00;                                           /* LPCM (the rate and size are not repeated) */
    ai[6] = 0x00;
    ai[7] = 0x00;                                           /* CA: FL/FR */
    ai[8] = 0x00;
    int sum = 0;
    for (int i = 0; i < 9; i++) sum += ai[i];
    ai[3] = (uint8_t)(-sum);
    /* As Linux does: stop the frame, write packet 0, then start it again. The
     * data index auto-increments. */
    hda_cmd(cad, pin, HDA_VERB_STD(HDA_VERB_SET_DIP_INDEX, 0x00));                  /* DIP packet 0, byte 0 */
    hda_cmd(cad, pin, HDA_VERB_STD(HDA_VERB_SET_DIP_XMIT_CTRL, HDA_DIP_DISABLE));                  /* stop transmitting */
    hda_cmd(cad, pin, HDA_VERB_STD(HDA_VERB_SET_DIP_INDEX, 0x00));                  /* back to byte 0 */
    for (int i = 0; i < 9; i++) hda_cmd(cad, pin, HDA_VERB_STD(HDA_VERB_SET_DIP_DATA, ai[i]));
    hda_cmd(cad, pin, HDA_VERB_STD(HDA_VERB_SET_DIP_INDEX, 0x00));                  /* byte 0 for the start */
    hda_cmd(cad, pin, HDA_VERB_STD(HDA_VERB_SET_DIP_XMIT_CTRL, HDA_DIP_TRANSMIT | HDA_DIP_BEST_EFFORT));                  /* transmit, best effort */
}
/* The converter carries the channel count; the pin carries the CEA slot map
 * (slot -> converter channel). Linux's stereo map is used for the slots the
 * stream does not fill. */
static void hdmi_converter(int cad, int cvt, int pin, int channels)
{
    static const uint8_t slots[8] = { 0x00, 0x11, 0xF2, 0xF3, 0xF4, 0xF5, 0xF6, 0xF7 };
    if (channels < 1 || channels > 8) channels = 2;
    hda_cmd(cad, cvt, hda_verb_set_conv_stream(cvt, 0, 0));   /* DIG1: digital output enabled */
    /* Actually use the standard verb for DIG1 enable: verb 0x70D with payload 0x01 */
    hda_cmd(cad, cvt, HDA_VERB_STD(HDA_VERB_SET_DIGITAL_CONV_CTRL, 0x01));  /* DIG1: digital output enabled */
    hda_cmd(cad, cvt, HDA_VERB_STD(HDA_VERB_SET_CHANNEL_COUNT, channels - 1));          /* converter channel count */
    for (int i = 0; i < 8; i++) hda_cmd(cad, pin, HDA_VERB_STD(HDA_VERB_SET_HDMI_PIN_CTRL, slots[i]));
}
/* Reset the output stream and start it on the ring with stream format `fmt`
 * (the ring's sample size is ring_bps): one BDL entry per ring buffer. */
static void hda_stream_start(uint16_t fmt)
{
    R8(sd) &= ~2;                                            /* stop */
    for (int i = 0; i < 1000 && (R8(sd) & 2); i++) spin(1);
    R8(sd) |= 1; for (int i = 0; i < 1000 && !(R8(sd) & 1); i++) spin(1);
    R8(sd) &= ~1; for (int i = 0; i < 1000 && (R8(sd) & 1); i++) spin(1);
    R8(sd + 3) = 0x1C;                                       /* clear stream status */
    uint8_t *base = (uint8_t *)ring;
    for (int i = 0; i < NBUF; i++) {
        hda_bdl[i * 4] = (uint32_t)(uintptr_t)(base + i * HBUF); hda_bdl[i * 4 + 1] = 0;
        hda_bdl[i * 4 + 2] = HBUF; hda_bdl[i * 4 + 3] = 0;
    }
    R32(sd + 0x08) = NBUF * HBUF;
    R16(sd + 0x0C) = NBUF - 1;
    R16(sd + 0x12) = fmt;
    R32(sd + 0x18) = (uint32_t)(uintptr_t)hda_bdl; R32(sd + 0x1C) = 0;
    R8(sd + 2) = (R8(sd + 2) & 0x0F) | (1 << 4);             /* stream tag 1 */
    R8(sd) |= 2;                                             /* run */
}
/* the codec owns the audio infoframe; the GPU display engine embeds it in the
 * HDMI/DP signal when its video path carries audio */
static void hda_digital_start(int cad, bool report)
{
    for (int k = 0; k < hda_npins; k++) {
        if (!hda_pins[k].digital) continue;
        int pin = hda_pins[k].nid, cvt = hda_pins[k].dac;
        if (pin == 0) continue;                              /* DAC-only fallback */
        /* Some codecs (Haswell and later, and many GPUs) mute the pin amp
         * again on every stream start: set it back to 0 dB and unmuted. */
        amp_unmute(cad, cvt, afg_out_amp);
        amp_unmute(cad, pin, afg_out_amp);
        hda_cmd(cad, pin, hda_verb_set_pin_ctrl(pin, HDA_PIN_OUT_ENABLE));              /* output enable (again) */
        hdmi_converter(cad, cvt, pin, 2);
        hdmi_infoframe(cad, pin, 2);
        if (!report) continue;
        uint32_t sense = hda_cmd(cad, pin, hda_verb_get_pin_sense(pin));
        diag("HDMI/DP pin %d: infoframe sent, presence %d, ELD %d\n",
             pin, !!(sense & (1u << 31)), !!(sense & (1u << 30)));
    }
}
/* The HDA stream format word for a rate and sample size, 2 channels: a 48 or
 * 44.1 kHz base (bit 14), a multiplier (bits 13:11, n-1) and a divisor (bits
 * 10:8, n-1), then the size (bits 6:4: 8, 16, 20, 24, 32) and channels-1. */
static const struct { int rate; uint16_t f; int cap; } hda_rates[] = {
    {  8000, (0 << 14) | (0 << 11) | (5 << 8), 0 },         /* 48 / 6 */
    { 11025, (1 << 14) | (0 << 11) | (3 << 8), 1 },         /* 44.1 / 4 */
    { 16000, (0 << 14) | (0 << 11) | (2 << 8), 2 },         /* 48 / 3 */
    { 22050, (1 << 14) | (0 << 11) | (1 << 8), 3 },         /* 44.1 / 2 */
    { 32000, (0 << 14) | (1 << 11) | (2 << 8), 4 },         /* 48 * 2 / 3 */
    { 44100, (1 << 14), 5 },
    { 48000, 0, 6 },
    { 88200, (1 << 14) | (1 << 11), 7 },                    /* 44.1 * 2 */
    { 96000, (1 << 11), 8 },                                /* 48 * 2 */
};
static uint16_t hda_fmt_word(int rate, int bits)
{
    uint16_t f = 0;
    for (unsigned i = 0; i < ARRAY_LEN(hda_rates); i++) if (hda_rates[i].rate == rate) f = hda_rates[i].f;
    int b = bits == 8 ? 0 : bits == 16 ? 1 : bits == 20 ? 2 : bits == 24 ? 3 : 1;
    return (uint16_t)(f | (b << 4) | 1);
}
static const char *hda_vendor(uint32_t vid) {
    switch (vid >> 16) {
    case 0x10ec: return "Realtek";
    case 0x10de: return "NVIDIA";
    case 0x8086: return "Intel";
    case 0x1002: return "AMD";
    case 0x14f1: return "Conexant";
    case 0x8384: return "SigmaTel/IDT";
    case 0x11d4: return "Analog Devices";
    case 0x1106: return "VIA";
    case 0x1039: return "SiS";
    case 0x1022: return "AMD";
    case 0x1013: return "Cirrus Logic";
    case 0x13f6: return "C-Media";
    case 0x1af4: return "QEMU";
    default: return "codec";
    }
}
static bool hda_init(pci_dev_t *p) {
    pci_enable(p, false, true);                              /* memory space + bus master, no INTx */
    if (p->vendor != 0x1002 && p->vendor != 0x1022) {        /* TCSEL = TC0 (as Linux does; avoids static on some codecs) */
        uint32_t v = pci_cfg_read(p->bus, p->dev, p->fn, 0x44);
        pci_cfg_write(p->bus, p->dev, p->fn, 0x44, v & ~7u);
    }
    bool is_io = false;
    uint64_t phys = pci_bar64(p, 0, &is_io);
    if (!phys || is_io) return false;
    uintptr_t bar;
    if (phys > 0xFFFFFFFFull) {                              /* 64-bit BAR above 4 GiB: map it explicitly */
        bar = paging_map_mmio(phys, 0x4000);
        if (!bar) { strlcpy(hda_why, "HDA BAR could not be mapped", sizeof hda_why); return false; }
    } else { bar = (uintptr_t)phys; paging_set_uncached(bar); }
    hda = (volatile uint8_t *)(uintptr_t)bar;
    hda_diag[0] = 0; hda_dead = false; use_immediate = false; hda_npins = 0; hda_digital = false; hda_probe_digital = false;
    diag("controller %04x:%04x\n", p->vendor, p->device);
    /* Make sure the controller cannot raise an interrupt while we probe it
     * (firmware may have left INTCTL enabled; INTx is disabled by pci_enable). */
    R32(0x20) = 0; R8(0x5D) = 0x05;
    /* controller reset */
    R8(0x4C) = 0; R8(0x5C) = 0;                              /* stop the rings before resetting */
    R32(0x08) &= ~1u;
    for (int i = 0; i < 1000 && (R32(0x08) & 1); i++) spin(10);
    spin(100);
    R32(0x08) |= 1;
    for (int i = 0; i < 1000 && !(R32(0x08) & 1); i++) spin(10);
    uint16_t codecs = 0;
    for (int t = 0; t < 50 && !(codecs = R16(0x0E)); t++) sleep_ms(10);   /* codecs report in within ~1 ms; allow 500 */
    if (!codecs) { strlcpy(hda_why, "HDA controller found, no codec answered", sizeof hda_why); klog("hda: no codec found"); return false; }
    R32(0x20) = 0;                                          /* no interrupts: we poll */
    /* CORB / RIRB rings */
    corb = kmalloc_aligned_low(1024, 128); rirb = kmalloc_aligned_low(2048, 128);
    if (!corb || !rirb) { strlcpy(hda_why, "not enough low memory for HDA rings", sizeof hda_why); return false; }
    memset(corb, 0, 1024); memset(rirb, 0, 2048);
    spin(100);
    R32(0x40) = (uint32_t)(uintptr_t)corb; R32(0x44) = 0;
    R8(0x4E) = (R8(0x4E) & 0xF0) | 2;
    R16(0x4A) = 0x8000; for (int i = 0; i < 1000 && !(R16(0x4A) & 0x8000); i++) spin(1);
    R16(0x4A) = 0; for (int i = 0; i < 1000 && (R16(0x4A) & 0x8000); i++) spin(1);
    R16(0x48) = 0;
    R32(0x50) = (uint32_t)(uintptr_t)rirb; R32(0x54) = 0;
    R8(0x5E) = (R8(0x5E) & 0xF0) | 2;
    R16(0x58) = 0x8000; rirb_rp = 0;
    /* As Linux does: a response "interrupt" after every response, acknowledged in
     * corb_cmd. Controllers count responses and stop taking commands when the count
     * is reached until the flag is acknowledged, and the flag only exists with RIRB
     * interrupts enabled (no CPU interrupt: INTCTL stays 0). Without this the codec
     * stops answering after RINTCNT responses: enough for QEMU's small codec, not for
     * big ones like VMware's Realtek-style codec. */
    R16(0x5A) = 1;
    R8(0x4C) = 2; R8(0x5C) = 3;                              /* CORB run; RIRB DMA + response flag */
    /* A codec can be an analog one, an HDMI/DP one, or both on different
     * function groups. Try every codec present and every audio function group
     * in it, and use the first that has an analog output converter: the first
     * codec is not necessarily the one the speakers are on. */
    int cad = -1, afg = 0, dacs[MAX_DACS], ndacs = 0, pins = 0;
    bool chosen_digital = false;
    uint32_t vid = 0;
    bool queried = false;
    /* Prefer an analog output on any codec/function group; accept an HDMI/DP
     * converter only when the whole controller has no analog codec. Within a
     * direction, prefer a function group with real pins over a DAC-only
     * fallback so a second codec/function group with a Line out is not hidden. */
    for (int want_digital = 0; want_digital < 2 && !ndacs; want_digital++) {
        for (int need_pins = 1; need_pins >= 0 && !ndacs; need_pins--) {
            for (int c = 0; c < 15 && !ndacs; c++) {
                if (!(codecs & (1 << c))) continue;
                uint32_t v = param(c, 0, 0x00);
                if (!queried) {
                    queried = true;
                    if (v == 0xFFFFFFFF || !v) {             /* rings answer nonsense: immediate commands */
                        R8(0x4C) = 0; R8(0x5C) = 0; use_immediate = true; hda_dead = false;
                        v = param(c, 0, 0x00);
                    }
                }
                if (hda_dead || !v || v == 0xFFFFFFFF) continue;
                if (!want_digital && !need_pins) diag("codec %d: %08x, %s commands\n", c, v, use_immediate ? "immediate" : "CORB/RIRB");
                uint32_t sub = param(c, 0, 0x04);
                for (int n = (sub >> 16) & 0xFF, k = 0; k < (int)(sub & 0xFF); k++, n++) {
                    if ((param(c, n, 0x05) & 0xFF) != 1) continue;   /* audio function group */
                    bool digital = false;
                    int nd = route_out(c, n, dacs, &pins, &digital);
                    if (nd && digital == (want_digital != 0) && (!need_pins || pins > 0)) {
                        ndacs = nd; cad = c; afg = n; vid = v; chosen_digital = digital; break;
                    }
                }
            }
        }
    }
    if (!ndacs) {
        char ids[64]; int len = 0;
        ids[0] = 0;
        for (int c = 0; c < 15 && len < (int)sizeof ids - 10; c++) {
            if (!(codecs & (1 << c))) continue;
            uint32_t v = param(c, 0, 0x00);
            if (!v || v == 0xFFFFFFFFu) continue;
            len += snprintf(ids + len, sizeof ids - len, "%s%d:%08x", len ? " " : "", c, v);
        }
        snprintf(hda_why, sizeof hda_why, "no analog output (codecs %s)", ids[0] ? ids : "none");
        klog("hda: no codec with an analog output converter (%s)", ids[0] ? ids : "none");
        return false;
    }
    hda_probe_digital = chosen_digital; hda_why[0] = 0;
    diag("using codec %d, function group %d: %d DAC(s), %d pin(s)\n", cad, afg, ndacs, pins);
    klog("hda: %s %08x codec on %04x:%04x", hda_vendor(vid), vid, p->vendor, p->device);
    if ((vid >> 16) == 0x10de) klog("hda: NVIDIA display audio codec %08x", vid);

    /* output stream 1 -> every DAC used */
    hda_ndacs = MIN(ndacs, MAX_DACS); hda_afg = afg; hda_digital = chosen_digital;
    for (int k = 0; k < hda_ndacs; k++) hda_dacs[k] = dacs[k];
    for (int k = 0; k < hda_ndacs; k++) {
        hda_cmd(cad, dacs[k], hda_verb_set_conv_stream(dacs[k], 1, 0));         /* stream 1, channel 0 */
        hda_cmd(cad, dacs[k], HDA_VERB_EXT(0x2, 0x0011));          /* 48 kHz, 16-bit, 2 channels */
    }
    uint16_t gcap = R16(0x00);
    int iss = (gcap >> 8) & 0xF, oss = (gcap >> 12) & 0xF;
    if (!oss) { strlcpy(hda_why, "HDA controller has no output streams", sizeof hda_why); klog("hda: no output streams"); return false; }
    sd = 0x80 + iss * 0x20;
    sd_index = iss;
    hda_bdl = kmalloc_aligned_low(NBUF * 16, 128);
    posbuf = kmalloc_aligned_low(256, 128);
    if (!hda_bdl || !posbuf) { strlcpy(hda_why, "not enough low memory for HDA DMA", sizeof hda_why); return false; }
    memset((void *)posbuf, 0, 256);
    R32(0x74) = 0; R32(0x70) = (uint32_t)(uintptr_t)posbuf | 1;   /* DMA position buffer on */
    hda_stream_start(0x0011);
    out_rate = 48000; hda_bits = 16;                    /* the format hda_init just programmed */
    if (chosen_digital) hda_digital_start(cad, true);
    else hda_apply_pin_selection(hda_npins ? hda_pins[0].nid : -1);
    /* is the DMA engine moving? */
    uint32_t l0 = R32(sd + 0x04), p0 = posbuf[sd_index * 2];
    sleep_ms(40);
    uint32_t l1 = R32(sd + 0x04), p1 = posbuf[sd_index * 2];
    bool moving = l1 != l0 || p1 != p0;
    diag("start: LPIB %x -> %x, position buffer %x -> %x\n", l0, l1, p0, p1);
    diag("output stream %d (registers at 0x%x), DMA %s\n", iss + 1, sd, moving ? "running" : "NOT moving");
    snprintf(devname, sizeof devname, "%s (%s, %04x:%04x, codec %08x)", chosen_digital ? "HDMI/DP audio" : "High Definition Audio", hda_vendor(vid), p->vendor, p->device, vid);
    klog("hda: %s, %d DAC(s), %d output pin(s)%s, DMA %s", devname, hda_ndacs, hda_npins, use_immediate ? ", immediate commands" : "", moving ? "running" : "not moving");
    return true;
}
/* Where is the stream? Two sources: the link position register (LPIB) and the
 * DMA position buffer the controller writes to memory (what Linux prefers).
 * A source counts only while it reads inside the buffer; if both are valid,
 * one that has stopped changing loses to one that moves. */
static int pos_src = -1;                  /* 0 LPIB, 1 position buffer, -1 none (timer estimate) */
static uint32_t last_lp = ~0u, last_pb = ~0u, lp_tick, pb_tick;
static int hda_position(void) {
    if (!hda || !sd) return -1;
    uint32_t cbl = NBUF * HBUF, now = timer_ticks();
    uint32_t lp = R32(sd + 0x04), pb = posbuf ? posbuf[sd_index * 2] : ~0u;
    if (lp != last_lp) { last_lp = lp; lp_tick = now; }
    if (pb != last_pb) { last_pb = pb; pb_tick = now; }
    bool lp_ok = lp < cbl, pb_ok = pb < cbl;
    bool lp_live = lp_ok && now - lp_tick < 100, pb_live = pb_ok && now - pb_tick < 100;
    if (lp_ok && (lp_live || !pb_live)) { pos_src = 0; return lp / HBUF; }
    if (pb_ok) { pos_src = 1; return pb / HBUF; }
    pos_src = -1;
    return -1;
}
static void hda_regs(char *b, int cap) {
    snprintf(b, cap, "SDCTL %06x STS %02x LPIB %x posbuf %x CBL %x (from %s)\n",
             R32(sd) & 0xFFFFFF, R8(sd + 3), R32(sd + 0x04), posbuf ? posbuf[sd_index * 2] : 0, R32(sd + 0x08),
             pos_src == 0 ? "LPIB" : pos_src == 1 ? "posbuf" : "timer");
}

/* ======================= AC'97 ======================= */
static uint16_t nam, nabm;
static uint32_t *ac_bdl;
static bool ac97_init(pci_dev_t *p) {
    uint32_t cmd = pci_cfg_read(p->bus, p->dev, p->fn, 0x04);
    pci_cfg_write(p->bus, p->dev, p->fn, 0x04, (cmd & 0xFFFF) | 0x05);
    nam = pci_cfg_read(p->bus, p->dev, p->fn, 0x10) & ~1u;
    nabm = pci_cfg_read(p->bus, p->dev, p->fn, 0x14) & ~1u;
    if (!nam || !nabm) return false;
    outl(nabm + 0x2C, 0x00000002);                           /* leave cold reset */
    sleep_ms(50);
    for (int i = 0; i < 100 && !(inl(nabm + 0x30) & 0x100); i++) sleep_ms(2);
    outw(nam + 0x00, 0);                                     /* reset mixer */
    outw(nam + 0x26, 0);                                     /* power up every section */
    for (int i = 0; i < 100 && (inw(nam + 0x26) & 0x0F) != 0x0F; i++) sleep_ms(1);
    outw(nam + 0x02, 0x0000);                                /* master: 0 dB, unmuted */
    outw(nam + 0x04, 0x0000);                                /* headphones */
    outw(nam + 0x18, 0x0808);                                /* PCM out */
    if (inw(nam + 0x28) & 1) { outw(nam + 0x2A, inw(nam + 0x2A) | 1); outw(nam + 0x2C, RATE); }   /* variable rate: pin to 48 kHz */
    outb(nabm + 0x1B, 0x02);                                 /* reset PCM-out box */
    for (int i = 0; i < 1000 && (inb(nabm + 0x1B) & 2); i++) io_wait();
    ac_bdl = kmalloc_aligned_low(NBUF * 8, 8);
    if (!ac_bdl) return false;
    for (int i = 0; i < NBUF; i++) { ac_bdl[i * 2] = (uint32_t)(uintptr_t)(ring + i * BUFFRAMES * 2); ac_bdl[i * 2 + 1] = BUFFRAMES * 2; }
    outl(nabm + 0x10, (uint32_t)(uintptr_t)ac_bdl);
    static const struct { uint16_t v; const char *n; } vn[] = { { 0x8086, "Intel" }, { 0x10DE, "nVidia nForce" }, { 0x1022, "AMD" }, { 0x1039, "SiS" } };
    const char *vend = "";
    for (unsigned i = 0; i < ARRAY_LEN(vn); i++) if (vn[i].v == p->vendor) vend = vn[i].n;
    snprintf(devname, sizeof devname, "%s%sAC'97 Audio Controller (%04x:%04x)", vend, *vend ? " " : "", p->vendor, p->device);
    klog("ac97: %s, mixer %x, bus master %x", devname, nam, nabm);
    return true;
}
static int ac97_position(void) { return inb(nabm + 0x14) & (NBUF - 1); }


/* ======================= Ensoniq AudioPCI (ES1370, ES1371/ES1373) =======================
 * DAC2 plays our ring as one looping "frame"; its position is read from the
 * frame count register (page 0x0C, offset 0x3C, upper half in longwords). */
static uint16_t es_io;
#define ES_CTRL 0x00
#define ES_STATUS 0x04
#define ES_PAGE 0x0C
#define ES1370_CODEC 0x10
#define ES1371_SRC 0x10
#define ES1371_CODEC 0x14
#define ES1371_LEGACY 0x18
#define ES_SCTRL 0x20
#define ES_DAC2_COUNT 0x28
#define ES_DAC2_FRAMEADR 0x38
#define ES_DAC2_FRAMECNT 0x3C
#define ES_DAC2_EN 0x20
#define ES_SCTRL_P2_16BIT 0x08
#define ES_SCTRL_P2_STEREO 0x04
#define ES_SCTRL_P2_INT_EN (1u << 9)
#define ES_STATUS_DAC2 (1u << 1)
static uint32_t es_ctrl, es_sctrl;
static uint32_t es_restarts, es_acks;
/* DAC2 plays the whole ring in a loop. Its sample counter is set to the whole ring
 * and its end-of-count interrupt enabled (as Linux does) but acknowledged by
 * polling (es_service): VMware's ES1371 stops at the end of a count until that
 * interrupt has been acknowledged. The PCI interrupt line itself is disabled. */
static void es_start_dac2(uint32_t ctrl_bits) {
    es_ctrl = ctrl_bits;
    outl(es_io + ES_CTRL, es_ctrl);                        /* DAC2 off while it is set up */
    outl(es_io + ES_PAGE, 0x0C);
    outl(es_io + ES_DAC2_FRAMEADR, (uint32_t)(uintptr_t)ring);
    outl(es_io + ES_DAC2_FRAMECNT, NBUF * BUFBYTES / 4 - 1);
    es_sctrl = ES_SCTRL_P2_16BIT | ES_SCTRL_P2_STEREO | (2u << 19) | ES_SCTRL_P2_INT_EN;   /* end increment 2 for 16-bit */
    outl(es_io + ES_SCTRL, es_sctrl);
    outl(es_io + ES_DAC2_COUNT, NBUF * BUFFRAMES - 1);     /* one end-of-count per trip round the ring */
    outl(es_io + ES_CTRL, es_ctrl | ES_DAC2_EN);
}
static void es_service(void) {                            /* timer interrupt: acknowledge DAC2's end of count */
    if (inl(es_io + ES_STATUS) & ES_STATUS_DAC2) {
        outl(es_io + ES_SCTRL, es_sctrl & ~ES_SCTRL_P2_INT_EN);
        outl(es_io + ES_SCTRL, es_sctrl);
        es_acks++;
    }
}
static uint32_t es_raw;
static int es_position(void) {
    outl(es_io + ES_PAGE, 0x0C);
    uint32_t v = inl(es_io + ES_DAC2_FRAMECNT);
    es_raw = v;
    uint32_t bytes = (v >> 16) * 4;
    if (bytes >= NBUF * BUFBYTES) return -1;
    return bytes / BUFBYTES;
}
static void es1370_codec(uint8_t reg, uint8_t val) {
    for (int i = 0; i < 2000 && (inl(es_io + ES_STATUS) & 0x400); i++) io_wait();   /* codec write in progress */
    outw(es_io + ES1370_CODEC, (reg << 8) | val);
}
static bool es1370_init(pci_dev_t *p) {
    uint32_t cmd = pci_cfg_read(p->bus, p->dev, p->fn, 0x04);
    pci_cfg_write(p->bus, p->dev, p->fn, 0x04, (cmd & 0xFFFF) | 0x05 | 0x400);   /* I/O, bus master, INTx off: we poll */
    uint32_t bar = pci_cfg_read(p->bus, p->dev, p->fn, 0x10);
    if (!(bar & 1)) return false;
    es_io = bar & ~3u;
    out_rate = 44100;                                      /* DAC2 clock: 1411200 / (div + 2) */
    uint32_t ctrl = 0x02 | (30u << 16);                    /* codec enable, divider 30 = 44100 Hz */
    outl(es_io + ES_CTRL, ctrl); outl(es_io + ES_SCTRL, 0);
    /* AK4531 codec: out of reset, master and voice (wave) at 0 dB, voice routed to the output */
    es1370_codec(0x16, 0x03); sleep_ms(2); es1370_codec(0x17, 0x00);
    es1370_codec(0x00, 0x00); es1370_codec(0x01, 0x00);
    es1370_codec(0x02, 0x06); es1370_codec(0x03, 0x06);
    es1370_codec(0x10, 0x00); es1370_codec(0x11, 0x0C);
    es_start_dac2(ctrl);
    snprintf(devname, sizeof devname, "Ensoniq AudioPCI ES1370 (%04x:%04x)", p->vendor, p->device);
    klog("es1370: %s at %x, 44.1 kHz", devname, es_io);
    return true;
}
/* ES1371/ES1373: an AC'97 codec plus a sample rate converter in front of the DACs */
#define SRC_RAM_WE (1u << 24)
#define SRC_RAM_BUSY (1u << 23)
#define SRC_DISABLE (1u << 22)
#define SRC_DIS_P1 (1u << 21)
#define SRC_DIS_P2 (1u << 20)
#define SRC_DIS_R1 (1u << 19)
#define SRC_KEEP (SRC_DISABLE | SRC_DIS_P1 | SRC_DIS_P2 | SRC_DIS_R1)
#define SMP_DAC1 0x70
#define SMP_DAC2 0x74
#define SMP_ADC 0x78
#define SMP_VOL_ADC 0x6C
#define SMP_VOL_DAC1 0x7C
#define SMP_VOL_DAC2 0x7E
#define SMP_TRUNC_N 0x00
#define SMP_INT_REGS 0x01
#define SMP_VFREQ_FRAC 0x03
static uint32_t src_ready(void) {
    uint32_t v = 0;
    for (int i = 0; i < 10000; i++) { v = inl(es_io + ES1371_SRC); if (!(v & SRC_RAM_BUSY)) break; io_wait(); }
    return v;
}
static void src_write(uint8_t addr, uint16_t data) {
    uint32_t r = src_ready() & SRC_KEEP;
    outl(es_io + ES1371_SRC, r | ((uint32_t)(addr & 0x7F) << 25) | SRC_RAM_WE | data);
}
/* AC'97 codec write, the way Linux does it: wait for the codec interface, then
 * write while the sample rate converter is in a safe state (writes at other
 * moments can be lost on real chips) */
static void es1371_codec(uint8_t reg, uint16_t val) {
    for (int i = 0; i < 10000 && (inl(es_io + ES1371_CODEC) & (1u << 30)); i++) io_wait();   /* write in progress */
    uint32_t x = src_ready();
    outl(es_io + ES1371_SRC, (x & SRC_KEEP) | 0x00010000);
    for (int i = 0; i < 10000 && (inl(es_io + ES1371_SRC) & 0x00870000) != 0; i++) {}
    for (int i = 0; i < 10000 && (inl(es_io + ES1371_SRC) & 0x00870000) != 0x00010000; i++) {}
    outl(es_io + ES1371_CODEC, ((uint32_t)(reg & 0x7F) << 16) | val);
    src_ready();
    outl(es_io + ES1371_SRC, x);
}
static int es1371_codec_read(uint8_t reg) {
    for (int i = 0; i < 10000 && (inl(es_io + ES1371_CODEC) & (1u << 30)); i++) io_wait();
    uint32_t x = src_ready();
    outl(es_io + ES1371_SRC, (x & SRC_KEEP) | 0x00010000);
    for (int i = 0; i < 10000 && (inl(es_io + ES1371_SRC) & 0x00870000) != 0; i++) {}
    for (int i = 0; i < 10000 && (inl(es_io + ES1371_SRC) & 0x00870000) != 0x00010000; i++) {}
    outl(es_io + ES1371_CODEC, ((uint32_t)(reg & 0x7F) << 16) | (1u << 23));   /* read */
    src_ready();
    outl(es_io + ES1371_SRC, x);
    for (int i = 0; i < 20000; i++) { uint32_t v = inl(es_io + ES1371_CODEC); if (v & (1u << 31)) return v & 0xFFFF; io_wait(); }
    return -1;
}
static void es1371_rate(uint8_t base, uint32_t rate) {
    uint32_t freq = ((rate << 15) + 1500) / 3000;
    uint32_t r = src_ready() & (SRC_DISABLE | SRC_DIS_P1 | SRC_DIS_R1);
    outl(es_io + ES1371_SRC, r | SRC_DIS_P2);              /* hold DAC2 while changing it */
    src_write(base + SMP_INT_REGS, (freq >> 5) & 0xFC00);  /* the low byte was cleared at init */
    src_write(base + SMP_VFREQ_FRAC, freq & 0x7FFF);
    r = src_ready() & (SRC_DISABLE | SRC_DIS_P1 | SRC_DIS_R1);
    outl(es_io + ES1371_SRC, r);
}
static bool es1371_init(pci_dev_t *p) {
    uint32_t cmd = pci_cfg_read(p->bus, p->dev, p->fn, 0x04);
    pci_cfg_write(p->bus, p->dev, p->fn, 0x04, (cmd & 0xFFFF) | 0x05 | 0x400);   /* I/O, bus master, INTx off: we poll */
    uint32_t bar = pci_cfg_read(p->bus, p->dev, p->fn, 0x10);
    if (!(bar & 1)) return false;
    es_io = bar & ~3u;
    outl(es_io + ES_CTRL, 1u << 14); inl(es_io + ES_CTRL); sleep_ms(1);   /* AC-link warm reset */
    outl(es_io + ES_CTRL, 0); outl(es_io + ES_SCTRL, 0); outl(es_io + ES1371_LEGACY, 0);
    /* sample rate converter: clear its RAM, unity volumes, 48 kHz on DAC2 */
    outl(es_io + ES1371_SRC, SRC_DISABLE);
    for (int i = 0; i < 0x80; i++) src_write(i, 0);
    src_write(SMP_DAC1 + SMP_TRUNC_N, 16 << 4); src_write(SMP_DAC1 + SMP_INT_REGS, 16 << 10);
    src_write(SMP_DAC2 + SMP_TRUNC_N, 16 << 4); src_write(SMP_DAC2 + SMP_INT_REGS, 16 << 10);
    src_write(SMP_VOL_ADC, 1 << 12); src_write(SMP_VOL_ADC + 1, 1 << 12);
    src_write(SMP_VOL_DAC1, 1 << 12); src_write(SMP_VOL_DAC1 + 1, 1 << 12);
    src_write(SMP_VOL_DAC2, 1 << 12); src_write(SMP_VOL_DAC2 + 1, 1 << 12);
    es1371_rate(SMP_DAC2, 48000);
    src_ready(); outl(es_io + ES1371_SRC, 0);              /* SRC on */
    /* AC'97 codec: reset, power up, unmute master and PCM */
    es1371_codec(0x00, 0); sleep_ms(20);
    es1371_codec(0x26, 0x0000);
    /* wait until the codec says its DAC, ADC, mixer and reference are ready (Linux waits the
     * same way): volume writes made before that can be lost */
    int pw = -1;
    for (int i = 0; i < 50; i++) { pw = es1371_codec_read(0x26); if (pw >= 0 && (pw & 0x0F) == 0x0F) break; sleep_ms(4); }
    es1371_codec(0x02, 0x0000); es1371_codec(0x04, 0x0000); es1371_codec(0x18, 0x0808);
    out_rate = 48000;
    es_start_dac2(0);
    /* and once more with the DAC running, for codecs that ignore them while idle */
    es1371_codec(0x02, 0x0000); es1371_codec(0x18, 0x0808);
    klog("es1371: codec power %04x, master %04x, PCM %04x", pw & 0xFFFF, es1371_codec_read(0x02) & 0xFFFF, es1371_codec_read(0x18) & 0xFFFF);
    snprintf(devname, sizeof devname, "%s (%04x:%04x)", p->device == 0x1371 ? "Ensoniq AudioPCI ES1371" : p->vendor == 0x1102 ? "Creative Ectiva EV1938" : "Ensoniq AudioPCI ES1373", p->vendor, p->device);
    klog("es1371: %s at %x", devname, es_io);
    return true;
}

/* ======================= Sound Blaster 16 =======================
 * 16-bit stereo, auto-initialising ISA DMA over the whole ring; the position
 * comes from the DMA controller's count register. ISA DMA can only reach the
 * first 16 MiB and must not cross a 128 KiB boundary, so the ring lives in a
 * fixed low-memory area (2 MiB, below every other user). */
#define ISA_DMA_AREA 0x00200000u
static uint16_t sb_base;
static int sb_dma = 5, sb_irq = 5;
static bool sb_reset(uint16_t base) {
    outb(base + 6, 1); spin(10); outb(base + 6, 0);
    for (int i = 0; i < 2000; i++) { if ((inb(base + 0xE) & 0x80) && inb(base + 0xA) == 0xAA) return true; spin(5); }
    return false;
}
static void dsp_w(uint8_t v) { for (int i = 0; i < 20000 && (inb(sb_base + 0xC) & 0x80); i++) {} outb(sb_base + 0xC, v); }
static int dsp_r(void) { for (int i = 0; i < 20000; i++) if (inb(sb_base + 0xE) & 0x80) return inb(sb_base + 0xA); return -1; }
static void sb_mix(uint8_t reg, uint8_t val) { outb(sb_base + 4, reg); outb(sb_base + 5, val); }
static uint8_t sb_mix_r(uint8_t reg) { outb(sb_base + 4, reg); return inb(sb_base + 5); }
static void sb_irq_handler(regs_t *r) { (void)r; inb(sb_base + 0xF); inb(sb_base + 0xE); }   /* acknowledge 16- and 8-bit */
static const uint8_t dma_addr_port[8] = { 0x00, 0x02, 0x04, 0x06, 0xC0, 0xC4, 0xC8, 0xCC };
static const uint8_t dma_count_port[8] = { 0x01, 0x03, 0x05, 0x07, 0xC2, 0xC6, 0xCA, 0xCE };
static const uint8_t dma_page_port[8] = { 0x87, 0x83, 0x81, 0x82, 0x8F, 0x8B, 0x89, 0x8A };
static bool sb16_init(void) {
    static const uint16_t bases[] = { 0x220, 0x240, 0x260, 0x280 };
    for (unsigned i = 0; i < ARRAY_LEN(bases) && !sb_base; i++) if (sb_reset(bases[i])) sb_base = bases[i];
    if (!sb_base) return false;
    dsp_w(0xE1);
    int major = dsp_r(), minor = dsp_r();
    if (major < 4) { klog("sb16: DSP %d.%02d at %x is older than a Sound Blaster 16", major, minor, sb_base); sb_base = 0; return false; }
    uint8_t irqsel = sb_mix_r(0x80), dmasel = sb_mix_r(0x81);
    sb_irq = irqsel & 2 ? 5 : irqsel & 4 ? 7 : irqsel & 8 ? 10 : irqsel & 1 ? 9 : 5;
    sb_dma = dmasel & 0x20 ? 5 : dmasel & 0x40 ? 6 : dmasel & 0x80 ? 7 : 5;
    out_rate = 44100;
    ring = (int16_t *)(uintptr_t)ISA_DMA_AREA;
    memset(ring, 0, NBUF * BUFBYTES);
    /* 8237 slave controller: channel sb_dma, single mode, auto-init, memory -> device */
    int c = sb_dma & 3;
    uint32_t a = ISA_DMA_AREA, words = NBUF * BUFBYTES / 2;
    outb(0xD4, 0x04 | c);                                  /* mask */
    outb(0xD8, 0);                                         /* clear flip-flop */
    outb(0xD6, 0x58 | c);
    outb(dma_addr_port[sb_dma], (a >> 1) & 0xFF); outb(dma_addr_port[sb_dma], (a >> 9) & 0xFF);
    outb(dma_page_port[sb_dma], (a >> 16) & 0xFE);
    outb(dma_count_port[sb_dma], (words - 1) & 0xFF); outb(dma_count_port[sb_dma], ((words - 1) >> 8) & 0xFF);
    outb(0xD4, c);                                         /* unmask */
    irq_install(sb_irq, sb_irq_handler);
    sb_mix(0x22, 0xFF); sb_mix(0x30, 0xF8); sb_mix(0x31, 0xF8); sb_mix(0x32, 0xF8); sb_mix(0x33, 0xF8);
    dsp_w(0xD1);                                           /* speaker on */
    dsp_w(0x41); dsp_w(out_rate >> 8); dsp_w(out_rate & 0xFF);
    uint32_t blk = BUFFRAMES * 2 - 1;                      /* samples per interrupt - 1 */
    dsp_w(0xB6); dsp_w(0x30); dsp_w(blk & 0xFF); dsp_w(blk >> 8);   /* 16-bit, auto-init, FIFO; stereo signed */
    snprintf(devname, sizeof devname, "Creative Sound Blaster 16 (DSP %d.%02d, port %x, IRQ %d, DMA %d)", major, minor, sb_base, sb_irq, sb_dma);
    klog("sb16: %s", devname);
    return true;
}
static int sb16_position(void) {
    outb(0xD8, 0);
    uint16_t lo = inb(dma_count_port[sb_dma]), hi = inb(dma_count_port[sb_dma]);
    uint32_t left = ((hi << 8) | lo) + 1, words = NBUF * BUFBYTES / 2;
    if (left > words) left = words;
    uint32_t pos = (words - left) * 2;
    return pos / BUFBYTES;
}

static void mix_into(int16_t *out, int frames);

/* ======================= Crystal CS4231A / Windows Sound System (ISA) =======================
 * The codec's four registers (index, data, status, PIO) sit at base+4 on a WSS
 * card (QEMU puts them at 0x534). Playback is 16-bit stereo at 48 kHz from an
 * 8-bit ISA DMA channel in auto-init mode over the whole ring; the position is
 * the DMA controller's remaining count. */
static uint16_t wss;                                  /* codec index register */
static int wss_dma = 3, wss_irq = 9;
static uint8_t wss_rd(uint8_t r) { outb(wss, r & 0x1F); return inb(wss + 1); }
static void wss_wr(uint8_t r, uint8_t v, bool mce) { outb(wss, (r & 0x1F) | (mce ? 0x40 : 0)); outb(wss + 1, v); }
static bool wss_ready(void) { for (int i = 0; i < 20000; i++) { if (!(inb(wss) & 0x80)) return true; io_wait(); } return false; }
static void wss_irq_handler(regs_t *r) { (void)r; outb(wss + 2, 0); }            /* acknowledge */
static bool wss_probe(uint16_t base) {
    uint8_t idx = inb(base);
    if (idx == 0xFF) return false;                   /* nothing on the bus */
    wss = base;
    if (!wss_ready()) { wss = 0; return false; }
    uint8_t old = wss_rd(0);                         /* left input control: read/write test */
    wss_wr(0, 0x45, false); bool ok = wss_rd(0) == 0x45;
    wss_wr(0, old, false);
    uint8_t id = wss_rd(12) & 0x0F;                  /* 0x0A on a CS4231, 0x09 on an AD1848 */
    if (!ok || (id != 0x0A && id != 0x09)) { wss = 0; return false; }
    return true;
}
static bool wss_init(void) {
    static const uint16_t bases[] = { 0x534, 0x608, 0xE84, 0xF44 };
    for (unsigned i = 0; i < ARRAY_LEN(bases) && !wss; i++) wss_probe(bases[i]);
    if (!wss) return false;
    bool cs4231 = (wss_rd(12) & 0x0F) == 0x0A;
    out_rate = 48000;
    ring = (int16_t *)(uintptr_t)ISA_DMA_AREA;
    memset(ring, 0, NBUF * BUFBYTES);
    /* 8237 master controller, 8-bit channel: single mode, auto-init, memory -> device */
    int c = wss_dma & 3;
    uint32_t a = ISA_DMA_AREA, bytes = NBUF * BUFBYTES;
    outb(0x0A, 0x04 | c);
    outb(0x0C, 0);
    outb(0x0B, 0x58 | c);
    outb(dma_addr_port[c], a & 0xFF); outb(dma_addr_port[c], (a >> 8) & 0xFF);
    outb(dma_page_port[c], (a >> 16) & 0xFF);
    outb(dma_count_port[c], (bytes - 1) & 0xFF); outb(dma_count_port[c], ((bytes - 1) >> 8) & 0xFF);
    outb(0x0A, c);
    /* format: 48 kHz (24.576 MHz crystal, divider code 6), 16-bit linear, stereo; then autocalibrate */
    wss_wr(9, 0x08, true);                           /* ACAL, playback off, DMA mode */
    wss_wr(8, 0x5C, true);
    wss_ready();
    outb(wss, 9);                                    /* leave mode-change: autocalibration runs */
    for (int i = 0; i < 2000 && (wss_rd(11) & 0x20); i++) io_wait();
    wss_wr(6, 0x00, false); wss_wr(7, 0x00, false);  /* DAC left/right: unmuted, 0 dB */
    if (cs4231) wss_wr(26, 0x00, false);             /* mono output on */
    uint32_t cnt = BUFFRAMES - 1;                    /* an interrupt per buffer */
    wss_wr(15, cnt & 0xFF, false); wss_wr(14, cnt >> 8, false);
    irq_install(wss_irq, wss_irq_handler);
    wss_wr(10, 0x02, false);                         /* interrupts on */
    outb(wss + 2, 0);
    wss_wr(9, 0x01, false);                          /* playback on */
    snprintf(devname, sizeof devname, "%s Windows Sound System (port %x, IRQ %d, DMA %d)", cs4231 ? "Crystal CS4231A" : "Analog Devices AD1848", wss - 4, wss_irq, wss_dma);
    klog("wss: %s", devname);
    return true;
}
static int wss_position(void) {
    int c = wss_dma & 3;
    outb(0x0C, 0);
    uint16_t lo = inb(dma_count_port[c]), hi = inb(dma_count_port[c]);
    uint32_t left = ((hi << 8) | lo) + 1, bytes = NBUF * BUFBYTES;
    if (left > bytes) left = bytes;
    return (bytes - left) / BUFBYTES;
}

/* ======================= VIA VT82C686 / VT8233-VT8251 AC'97 =======================
 * VIA's south bridges drive an AC'97 codec through their own scatter-gather
 * DMA engine. The 686 has one playback channel at 0x00; the 8233 family has
 * four "DXS" playback channels (0x00, 0x10, 0x20, 0x30) with a rate and volume
 * of their own; the first one is used. A table entry per ring buffer, the last
 * marked end-of-list, and the engine loops. Codec access is register 0x80. */
static uint16_t via_io;
static bool via_8233;
static uint32_t *via_tbl;
static bool via_codec_wait(void) { for (int i = 0; i < 5000; i++) { if (!(inl(via_io + 0x80) & 0x01000000)) return true; io_wait(); } return false; }
static void via_codec_wr(uint8_t reg, uint16_t val) { via_codec_wait(); outl(via_io + 0x80, ((uint32_t)reg << 16) | val); via_codec_wait(); }
static uint16_t via_codec_rd(uint8_t reg) {
    via_codec_wait(); outl(via_io + 0x80, 0x00800000 | ((uint32_t)reg << 16));
    for (int i = 0; i < 5000; i++) { uint32_t v = inl(via_io + 0x80); if (!(v & 0x01000000) && (v & 0x02000000)) return v & 0xFFFF; io_wait(); }
    return 0xFFFF;
}
static bool via_match(const pci_dev_t *p) { return p->vendor == 0x1106 && (p->device == 0x3058 || p->device == 0x3059); }
static bool via_init(pci_dev_t *p) {
    via_8233 = p->device == 0x3059;                   /* VT8233/A/C, VT8235, VT8237, VT8251 */
    bool io; uintptr_t b = pci_bar(p, 0, &io);
    if (!b || !io) return false;
    via_io = (uint16_t)b;
    pci_enable(p, true, false);
    /* AC-link: out of reset, link on, variable rate, SGD on (PCI config 0x41) */
    uint32_t r40 = pci_cfg_read(p->bus, p->dev, p->fn, 0x40);
    pci_cfg_write(p->bus, p->dev, p->fn, 0x40, (r40 & ~0xFF00u) | (0xCC << 8));
    sleep_ms(50);
    via_codec_wr(0x00, 0);                            /* codec reset */
    sleep_ms(20);
    if (via_codec_rd(0x26) == 0xFFFF) { klog("via: the AC'97 codec does not answer"); return false; }
    via_codec_wr(0x02, 0x0000); via_codec_wr(0x04, 0x0000); via_codec_wr(0x18, 0x0808);
    if (via_codec_rd(0x28) & 1) { via_codec_wr(0x2A, via_codec_rd(0x2A) | 1); via_codec_wr(0x2C, RATE); }
    via_tbl = kmalloc_aligned_low(NBUF * 8, 8);
    if (!via_tbl) return false;
    for (int i = 0; i < NBUF; i++) {
        via_tbl[i * 2] = (uint32_t)(uintptr_t)(ring + i * BUFFRAMES * 2);
        via_tbl[i * 2 + 1] = BUFBYTES | (i == NBUF - 1 ? 0x80000000u : 0);    /* EOL on the last: loop */
    }
    outb(via_io + 0x01, 0x40);                        /* stop channel 0 */
    outb(via_io + 0x00, 0xFF);                        /* clear its status */
    outl(via_io + 0x04, (uint32_t)(uintptr_t)via_tbl);
    if (via_8233) {
        outb(via_io + 0x02, 0x00); outb(via_io + 0x03, 0x00);       /* DXS volume: 0 dB */
        uint32_t rate = (uint32_t)(((uint64_t)RATE << 20) / 48000);
        outl(via_io + 0x08, 0x00300000 | (rate & 0xFFFFF) | 0xFF000000u);  /* 16-bit stereo, no stop index */
        outb(via_io + 0x01, 0xA0);                    /* start, auto-start (loop) */
    } else {
        outb(via_io + 0x02, 0xB0);                    /* auto-start, 16-bit, stereo */
        outb(via_io + 0x01, 0x80);                    /* start */
    }
    snprintf(devname, sizeof devname, "VIA %s AC'97 Audio Controller (1106:%04x)", via_8233 ? "VT8233/VT8235/VT8237" : "VT82C686", p->device);
    klog("via: %s at io %x", devname, via_io);
    return true;
}
static int via_position(void) {
    if (via_8233) return (inl(via_io + 0x0C) >> 24) % NBUF;          /* current descriptor index */
    uint32_t cur = inl(via_io + 0x04), base = (uint32_t)(uintptr_t)via_tbl;
    if (cur < base || cur > base + NBUF * 8) return -1;
    return ((cur - base) / 8 + NBUF - 1) % NBUF;                      /* it points past the entry being played */
}

/* ======================= C-Media CMI8738 / CMI8338 =======================
 * Channel 0 plays a ring of `total` dwords from FRAME1 (base) / FRAME2 (count).
 * Rates are a 3-bit code; 48 kHz is code 7. Volume is in the SB16-compatible
 * mixer at 0x22/0x23. */
static uint16_t cm_io;
static bool cm_match(const pci_dev_t *p) { return p->vendor == 0x13F6 && (p->device == 0x0100 || p->device == 0x0101 || p->device == 0x0111 || p->device == 0x0112); }
static bool cm_init(pci_dev_t *p) {
    bool io; uintptr_t b = pci_bar(p, 0, &io);
    if (!b || !io) return false;
    cm_io = (uint16_t)b;
    pci_enable(p, true, false);
    outl(cm_io + 0x00, inl(cm_io + 0x00) | 0x00040000);          /* reset channel 0 */
    io_wait(); outl(cm_io + 0x00, inl(cm_io + 0x00) & ~0x00040000u);
    outl(cm_io + 0x00, inl(cm_io + 0x00) & ~0x00000001u);        /* channel 0: playback */
    uint32_t f1 = inl(cm_io + 0x04) & ~(7u << 10);
    outl(cm_io + 0x04, f1 | (7u << 10));                         /* 48 kHz */
    outl(cm_io + 0x08, (inl(cm_io + 0x08) & ~3u) | 3u);          /* 16-bit stereo */
    outl(cm_io + 0x80, (uint32_t)(uintptr_t)ring);
    uint32_t dwords = NBUF * BUFBYTES / 4, per = BUFBYTES / 4;
    outl(cm_io + 0x84, ((per - 1) << 16) | (dwords - 1));
    static const uint8_t mixer[][2] = { { 0x30, 0xF8 }, { 0x31, 0xF8 }, { 0x32, 0xF8 }, { 0x33, 0xF8 }, { 0x3C, 0x1F } };
    for (unsigned i = 0; i < ARRAY_LEN(mixer); i++) { outb(cm_io + 0x23, mixer[i][0]); outb(cm_io + 0x22, mixer[i][1]); }
    outl(cm_io + 0x00, inl(cm_io + 0x00) | 0x00010000);          /* enable channel 0 */
    snprintf(devname, sizeof devname, "C-Media CMI%s PCI Audio (13f6:%04x)", p->device >= 0x0111 ? "8738" : "8338", p->device);
    klog("cmi: %s at io %x", devname, cm_io);
    return true;
}
static int cm_position(void) {
    uint32_t dwords = NBUF * BUFBYTES / 4, left = (inl(cm_io + 0x84) & 0xFFFF) + 1;
    if (left > dwords) return -1;
    return (int)((dwords - left) * 4 / BUFBYTES);
}

/* ======================= virtio-sound (QEMU/KVM, Proxmox) =======================
 * Control queue: PCM_INFO to find an output stream, then SET_PARAMS (48 kHz,
 * S16, stereo), PREPARE and START. Each ring buffer is one period sent on the
 * TX queue as {stream id, PCM data, status}; the device hands it back when it
 * has played it, which is how the position is known. */
static vdev_t vsnd;
static virtq_t vs_ctl, vs_tx;
static uint32_t vs_stream, vs_sent, vs_done;
static uint8_t *vs_req, *vs_resp;
static uint32_t *vs_hdr, *vs_status;            /* per slot: stream id; status + latency */
#define VS_SLOTS LEAD
static int64_t vs_control(const void *req, uint32_t rlen, uint32_t resp_len) {
    memcpy(vs_req, req, rlen);
    memset(vs_resp, 0, resp_len);
    vs_ctl.desc[0].addr = dma_addr(vs_req); vs_ctl.desc[0].len = rlen; vs_ctl.desc[0].flags = VQ_NEXT; vs_ctl.desc[0].next = 1;
    vs_ctl.desc[1].addr = dma_addr(vs_resp); vs_ctl.desc[1].len = resp_len; vs_ctl.desc[1].flags = VQ_WRITE; vs_ctl.desc[1].next = 0;
    uint16_t idx = vs_ctl.avail[1];
    vs_ctl.avail[2 + idx % vs_ctl.size] = 0;
    __asm__ volatile("mfence" ::: "memory");
    vs_ctl.avail[1] = idx + 1;
    __asm__ volatile("mfence" ::: "memory");
    virtio_notify(&vsnd, &vs_ctl);
    uint32_t t0 = timer_ticks();
    while (*(volatile uint16_t *)(vs_ctl.used + 2) == vs_ctl.last_used) if (timer_ticks() - t0 > 1000) return -1;
    vs_ctl.last_used++;
    uint32_t code; memcpy(&code, vs_resp, 4);
    return code;
}
static bool vsnd_match(const pci_dev_t *p) { return p->vendor == 0x1AF4 && p->device == 0x1059; }
static bool vsnd_init(pci_dev_t *p) {
    uint32_t got;
    memset(&vsnd, 0, sizeof vsnd);
    if (!virtio_transport(p, &vsnd) || !vsnd.modern || !virtio_negotiate(&vsnd, 0, &got)) { klog("virtio-snd: no usable transport"); return false; }
    if (!virtio_queue_setup(&vsnd, &vs_ctl, 0, 16) || !virtio_queue_setup(&vsnd, &vs_tx, 2, 64) || vs_tx.size < VS_SLOTS * 3) { klog("virtio-snd: queues unavailable"); return false; }
    virtio_driver_ok(&vsnd);
    uint32_t streams = virtio_cfg32(&vsnd, 4);
    vs_req = kmalloc_aligned(64, 64); vs_resp = kmalloc_aligned(4 + 32 * 8, 64);
    vs_hdr = kmalloc_aligned(VS_SLOTS * 4, 64); vs_status = kmalloc_aligned(VS_SLOTS * 8, 64);
    /* the first output stream */
    uint32_t n = MIN(streams, 8u), info[4] = { 0x0100, 0, n, 32 };
    if (vs_control(info, 16, 4 + 32 * n) != 0x8000) { klog("virtio-snd: PCM_INFO failed"); return false; }
    vs_stream = ~0u;
    for (uint32_t i = 0; i < n && vs_stream == ~0u; i++) {
        const uint8_t *e = vs_resp + 4 + 32 * i;
        uint64_t fmts, rates; memcpy(&fmts, e + 8, 8); memcpy(&rates, e + 16, 8);
        if (e[24] == 0 && (fmts & (1u << 5)) && e[25] <= 2 && e[26] >= 2) {      /* output, S16, stereo */
            vs_stream = i;
            out_rate = (rates & (1u << 7)) ? 48000 : (rates & (1u << 6)) ? 44100 : 48000;
        }
    }
    if (vs_stream == ~0u) { klog("virtio-snd: no 16-bit stereo output stream among %u", streams); return false; }
    struct { uint32_t code, stream, buffer, period, features; uint8_t channels, format, rate, pad; } __attribute__((packed)) sp =
        { 0x0101, vs_stream, VS_SLOTS * BUFBYTES, BUFBYTES, 0, 2, 5, (uint8_t)(out_rate == 44100 ? 6 : 7), 0 };
    uint32_t prep[2] = { 0x0102, vs_stream }, start[2] = { 0x0104, vs_stream };
    if (vs_control(&sp, sizeof sp, 4) != 0x8000 || vs_control(prep, 8, 4) != 0x8000) { klog("virtio-snd: stream setup refused"); return false; }
    vs_sent = vs_done = 0;
    for (int i = 0; i < VS_SLOTS; i++) vs_hdr[i] = vs_stream;
    if (vs_control(start, 8, 4) != 0x8000) { klog("virtio-snd: START refused"); return false; }
    snprintf(devname, sizeof devname, "VirtIO Sound (stream %u)", vs_stream);
    klog("virtio-snd: %s, %u streams", devname, streams);
    return true;
}
/* hand back played periods, and keep LEAD periods queued */
static void vsnd_refill(void) {
    /* The used index is 16-bit and device-controlled: bound the drain so a
     * bogus/jumping used index cannot stall the timer IRQ for 65k steps. */
    for (int n = 0; n < VS_SLOTS * 2 && *(volatile uint16_t *)(vs_tx.used + 2) != vs_tx.last_used; n++) {
        uint32_t id = *(volatile uint32_t *)(vs_tx.used + 4 + 8 * (vs_tx.last_used % vs_tx.size));
        vs_tx.last_used++; vs_done++;
        int b = (int)((id / 3) % VS_SLOTS);
        (void)b;
    }
    bool sent = false;
    while (vs_sent - vs_done < VS_SLOTS) {
        int slot = vs_sent % VS_SLOTS, buf = vs_sent % NBUF;
        int16_t *data = ring + buf * BUFFRAMES * 2;
        mix_into(data, BUFFRAMES);
        vq_desc_t *d = &vs_tx.desc[slot * 3];
        d[0].addr = dma_addr(&vs_hdr[slot]); d[0].len = 4; d[0].flags = VQ_NEXT; d[0].next = slot * 3 + 1;
        d[1].addr = dma_addr(data); d[1].len = BUFBYTES; d[1].flags = VQ_NEXT; d[1].next = slot * 3 + 2;
        d[2].addr = dma_addr(&vs_status[slot * 2]); d[2].len = 8; d[2].flags = VQ_WRITE; d[2].next = 0;
        uint16_t idx = vs_tx.avail[1];
        vs_tx.avail[2 + idx % vs_tx.size] = slot * 3;
        __asm__ volatile("mfence" ::: "memory");
        vs_tx.avail[1] = idx + 1;
        vs_sent++; sent = true;
    }
    if (sent) { __asm__ volatile("mfence" ::: "memory"); virtio_notify(&vsnd, &vs_tx); }
}

/* ======================= streams ======================= */
/* Sound that arrives a piece at a time (a Linux program writing to /dev/dsp): a ring of
 * 16-bit stereo frames at the mixer's rate that the mixer drains as it plays. */
static char off_reason[96];                    /* defined with the device code below */
static char audio_hint_text[400];              /* advice when the card is not HD Audio or does not play */
#define NSTREAM 16                             /* a web page can hold several players open at once */
#define SRING 16384                            /* frames: a third of a second at 48 kHz */
typedef struct { bool open; uint32_t rd, wr; int16_t buf[SRING * 2]; } stream_t;
static stream_t streams[NSTREAM];
int audio_stream_open(void) {
    if (!dev || off_reason[0]) return -1;
    uint32_t f = irq_save();
    int id = -1;
    for (int i = 0; i < NSTREAM; i++) if (!streams[i].open) { streams[i].open = true; streams[i].rd = streams[i].wr = 0; id = i; break; }
    irq_restore(f);
    return id;
}
void audio_stream_close(int id) { if (id >= 0 && id < NSTREAM) streams[id].open = false; }
int audio_stream_write(int id, const int16_t *pcm, int frames) {
    if (id < 0 || id >= NSTREAM || !streams[id].open) return -1;
    if (off_reason[0]) return -1;                 /* sound disabled: let the player stop instead of hanging */
    stream_t *s = &streams[id];
    uint32_t f = irq_save();
    int room = SRING - (int)(s->wr - s->rd), n = MIN(frames, room);
    if (n > 0) {
        uint32_t at = s->wr % SRING;
        int first = MIN(n, SRING - (int)at);
        memcpy(&s->buf[at * 2], pcm, (size_t)first * 2 * sizeof(int16_t));
        if (n > first) memcpy(&s->buf[0], pcm + first * 2, (size_t)(n - first) * 2 * sizeof(int16_t));
        s->wr += (uint32_t)n;
    }
    irq_restore(f);
    return n;
}
/* frames written and not yet heard: those in the ring and those already queued for the card */
int audio_stream_queued(int id) {
    if (id < 0 || id >= NSTREAM || !streams[id].open) return 0;
    return (int)(streams[id].wr - streams[id].rd) + LEAD * BUFFRAMES;
}
int audio_stream_room(int id) { return !off_reason[0] && id >= 0 && id < NSTREAM && streams[id].open ? SRING - (int)(streams[id].wr - streams[id].rd) : 0; }

/* ======================= mixer + task ======================= */
/* Nothing to mix: no open stream has queued frames and no voice is playing.
 * The refill path can clear the ring buffer directly instead of zeroing the
 * accumulator and converting frames of silence (important on emulated CPUs). */
static bool audio_mix_silent(void) {
    for (int id = 0; id < NSTREAM; id++)
        if (streams[id].open && streams[id].wr != streams[id].rd) return false;
    for (int v = 0; v < NVOICE; v++)
        if (voices[v].active && !voices[v].paused) return false;
    return true;
}
/* True when USB audio is the selected output and the mixer has something to
 * play. The USB task asks this so an idle (or unselected) USB output does not
 * keep feeding silence packets every couple of milliseconds. */
bool audio_usb_active(void)
{
    uint32_t f = irq_save();
    bool active = dev == DEV_USB && !off_reason[0] && !audio_mix_silent();
    irq_restore(f);
    return active;
}
static void mix_into(int16_t *out, int frames) {
    if (audio_mix_silent()) { memset(out, 0, (size_t)frames * 2 * sizeof(int16_t)); return; }
    static int32_t acc[BUFFRAMES * 2];
    memset(acc, 0, sizeof(int32_t) * frames * 2);
    int vol = audio_muted ? 0 : audio_volume;
    for (int id = 0; id < NSTREAM; id++) {
        stream_t *s = &streams[id];
        if (!s->open) continue;
        int n = MIN(frames, (int)(s->wr - s->rd));
        uint32_t at = s->rd % SRING;
        for (int i = 0; i < n; i++) {
            acc[i * 2] += s->buf[at * 2]; acc[i * 2 + 1] += s->buf[at * 2 + 1];
            if (++at == SRING) at = 0;
        }
        s->rd += n;
    }
    for (int v = 0; v < NVOICE; v++) {
        voice_t *vc = &voices[v];
        if (!vc->active || vc->paused) continue;
        int n = MIN((uint32_t)frames, vc->s->frames - vc->pos);
        const int16_t *src = vc->s->pcm + vc->pos * 2;
        if (vc->gain >= 100) {
            for (int i = 0; i < n * 2; i++) acc[i] += src[i];
        } else if (vc->gain > 0) {
            int g = vc->gain;
            for (int i = 0; i < n * 2; i++) acc[i] += src[i] * g / 100;
        }
        vc->pos += n;
        if (vc->pos >= vc->s->frames) vc->active = false;
    }
    for (int i = 0; i < frames * 2; i++) { int32_t s = acc[i] * vol / 100; out[i] = s > 32767 ? 32767 : s < -32768 ? -32768 : s; }
}
/* Keep LEAD buffers queued in front of the buffer the hardware is playing.
 * Buffers it has finished are cleared, so if we ever fall behind it plays
 * silence instead of repeating stale sound; if it has overtaken us, start
 * again just ahead of it. Runs with interrupts off (timer IRQ or irq_save). */
static int cur_position(void) {
    switch (dev) {
    case DEV_HDA: return hda_position();
    case DEV_AC97: return ac97_position();
    case DEV_SB16: return sb16_position();
    case DEV_WSS: return wss_position();
    case DEV_VIA: return via_position();
    case DEV_CMI: return cm_position();
    default: return es_position();
    }
}
static int last_cur = -1;
static uint32_t underruns, bad_positions;
/* When nothing is playing the ring only needs to be cleared once; after that
 * the card can loop over silence on its own without the timer interrupt
 * touching it every 16 ms. */
static uint32_t audio_silent_ticks;
static bool audio_refill_wake;
/* When the card reports no usable position, estimate it from the time since the
 * last good reading at the card's sample rate, so the buffers keep being filled
 * (some emulated cards play fine but report nonsense positions). */
static uint32_t est_bytes, est_tick;
static bool est_set;
/* One ring buffer: silence, or the mixer's next frames at the ring's sample size. */
static void clear_buf(int b) { memset((uint8_t *)ring + b * HBUF, ring_bps == 1 ? 0x80 : 0, HBUF); }
static void fill_buf(int b) {
    if (audio_mix_silent()) { clear_buf(b); return; }
    if (ring_bps == 2) { mix_into(ring + b * BUFFRAMES * 2, BUFFRAMES); return; }
    static int16_t tmp[BUFFRAMES * 2];
    mix_into(tmp, BUFFRAMES);
    if (ring_bps == 1) {
        uint8_t *o = (uint8_t *)ring + b * HBUF;
        for (int i = 0; i < BUFFRAMES * 2; i++) o[i] = (uint8_t)((tmp[i] >> 8) + 128);
    } else {
        uint32_t *o = (uint32_t *)((uint8_t *)ring + b * HBUF);
        for (int i = 0; i < BUFFRAMES * 2; i++) o[i] = (uint32_t)(uint16_t)tmp[i] << 16;
    }
}
static void refill(void) {
    if (dev == DEV_VIRTIO) { audio_refill_wake = false; vsnd_refill(); return; }   /* paced by the device handing periods back */
    int cur = cur_position();
    if (cur >= NBUF) cur = -1;                        /* out-of-range reading: use the time estimate */
    uint32_t now = timer_ticks();
    if (dev == DEV_ES1370 || dev == DEV_ES1371) {
        es_service();                                         /* acknowledge DAC2's end of count */
        /* stalled DAC2: restart it, but only a few times (restarting a channel can be
         * slow on a VM: never let it eat the machine) */
        static uint32_t es_last = ~0u, es_last_tick, es_restart_tick;
        if (es_raw != es_last) { es_last = es_raw; es_last_tick = now; }
        else if (now - es_last_tick > 300) {
            if (es_restarts >= 3) { audio_disable("the card stopped playing and did not restart"); return; }
            if (!es_restarts || now - es_restart_tick >= 2000) {
                es_restarts++; es_restart_tick = now;
                es_start_dac2(es_ctrl);
            }
            es_last_tick = now;
        }
    }
    if (cur >= 0) { est_bytes = cur * HBUF; est_tick = now; est_set = true; }
    else {
        bad_positions++;
        if (!est_set) { est_bytes = 0; est_tick = now; est_set = true; }
        uint64_t b = est_bytes + (uint64_t)(now - est_tick) * out_rate * 2 * ring_bps / 1000;
        cur = (int)((b / HBUF) % NBUF);
    }
    if (audio_refill_wake) {
        /* Waking from a long silent stretch: the ring is already all silence,
         * refill ahead of where the hardware is now without a stale gap. */
        audio_refill_wake = false;
        last_cur = cur;
        next_fill = (cur + 1) % NBUF;
    }
    if (last_cur >= 0)
        for (int b = last_cur; b != cur; b = (b + 1) % NBUF) clear_buf(b);
    last_cur = cur;
    int ahead = (next_fill - cur + NBUF) % NBUF;          /* 1 + buffers queued after the playing one */
    if (ahead == 0 || ahead > LEAD + 1) {                     /* hardware caught up with / passed us */
        if (ahead) underruns++;
        next_fill = (cur + 1) % NBUF;
        ahead = 1;
    }
    for (; ahead <= LEAD; ahead++) {
        fill_buf(next_fill);
        next_fill = (next_fill + 1) % NBUF;
    }
    if (dev == DEV_AC97) {
        outb(nabm + 0x15, (next_fill + NBUF - 1) % NBUF);     /* last valid buffer */
        if (!(inb(nabm + 0x1B) & 1)) outb(nabm + 0x1B, 0x01);   /* (re)start */
    }
}
/* Time budget: the sound work runs in the timer interrupt, so if the card makes it
 * slow (VM device models can block on the host's audio), sound is switched off
 * rather than letting it starve the desktop, keyboard and mouse. */
static uint64_t tsc_per_ms, budget_used, budget_start;
static void audio_tick(uint32_t t) {
    /* timer_ticks() advances by TIMER_STEP_MS (4 ms at 250 Hz), so every
     * interrupt is a multiple of 4: (t & 3) was always 0 and ran this at
     * 250 Hz instead of every fourth tick (62.5 Hz). */
    if (((t / TIMER_STEP_MS) & 3) != 0 || !dev || dev == DEV_USB || off_reason[0]) return;
    /* Keep refilling long enough to flush the queued sound out of the ring,
     * then leave the card looping over silence until a stream or voice starts.
     * VirtIO sound works the same way: its used ring is drained and refilled
     * when playback resumes, so it does not need a silence packet every tick. */
    if (audio_mix_silent()) {
        if (audio_silent_ticks > 40) return;
        audio_silent_ticks++;
    } else {
        if (audio_silent_ticks > 40) audio_refill_wake = true;
        audio_silent_ticks = 0;
    }
    uint64_t a = rdtsc();
    refill();
    if (!tsc_per_ms) return;
    uint64_t d = rdtsc() - a;
    if (d > tsc_per_ms * 20) { audio_disable("the sound card took too long to respond"); return; }
    budget_used += d;
    if (a - budget_start >= tsc_per_ms * 1000) {              /* each second: more than 15% of the CPU? */
        if (budget_used > tsc_per_ms * 150) { audio_disable("the sound card was using too much of the CPU"); return; }
        budget_used = 0; budget_start = a;
    }
}

static char off_reason[96];

/* ---- Virtual HDA controller ----
 * A machine can have no audio controller on the PCI bus and still play through
 * a USB headset. To keep the rest of the system on an HDA footing, the kernel
 * presents a software controller with one codec, one audio function group, a
 * DAC and a speaker pin. There is no register file behind it: its stream pulls
 * from the mixer on demand, and the USB audio driver hands those frames to its
 * isochronous endpoint. The physical jack stays whatever the hardware is. */
typedef struct {
    bool on;
    int rate;
    int codec, afg, dac, pin;
    uint32_t frames;
} vhda_t;
static vhda_t vhda;
static bool card_found, probed, audio_probing;

static void vhda_start(int rate)
{
    if (vhda.on) { vhda.rate = rate; return; }
    memset(&vhda, 0, sizeof vhda);
    vhda.on = true;
    vhda.rate = rate;
    vhda.codec = 0; vhda.afg = 1; vhda.dac = 2; vhda.pin = 3;
    klog("hda: virtual controller: codec %d, AFG %d, DAC %d -> pin %d (speaker), %d Hz",
         vhda.codec, vhda.afg, vhda.dac, vhda.pin, rate);
}
static void vhda_stop(void)
{
    if (!vhda.on) return;
    vhda.on = false;
    klog("hda: virtual controller gone");
}

static const char *pin_label(int devtype, bool digital)
{
    return hda_pin_label(devtype, digital);
}
static void pin_full_label(char *out, size_t cap, int devtype, bool digital, bool unconnected)
{
    snprintf(out, cap, "%s%s", pin_label(devtype, digital), unconnected ? " (not connected)" : "");
}
static void hda_apply_pin_selection(int selected_nid)
{
    if (selected_nid > 0) hda_selected_pin = selected_nid;
    for (int i = 0; i < hda_npins; i++) {
        int nid = hda_pins[i].nid;
        if (nid == 0) continue;
        bool sel = nid == selected_nid;
        uint8_t ctrl = sel
            ? (uint8_t)(HDA_PIN_OUT_ENABLE | (hda_pins[i].devtype == 2 ? HDA_PIN_HP_ENABLE : 0))
            : 0;
        hda_cmd(hda_cad, nid, hda_verb_set_pin_ctrl(nid, ctrl));
        if (sel) {
            /* Re-program the selector/mixer path to this pin and unmute every
             * widget on it, not only the pin and the final DAC. */
            plen = 0;
            find_dac_kind(hda_cad, nid, 0, hda_pins[i].digital);
            for (int j = 0; j < plen; j++) amp_unmute(hda_cad, path[j], afg_out_amp);
            amp_unmute(hda_cad, nid, afg_out_amp);
            amp_unmute(hda_cad, hda_pins[i].dac, afg_out_amp);
            if (hda_pins[i].eapd) hda_cmd(hda_cad, nid, hda_verb_set_eapd(nid, true, false));
            if (hda_pins[i].digital) hda_digital_start(hda_cad, false);
        }
    }
}
/* Re-read jack presence for the pins found at probe time (used by Scan again). */
static void hda_refresh_presence(void)
{
    if (!hda || hda_dead || !hda_cad || !hda_npins) return;
    for (int i = 0; i < hda_npins; i++) {
        int nid = hda_pins[i].nid;
        if (!nid || !hda_pins[i].present_known) continue;
        bool okp = false;
        uint32_t pcaps = hda_cmd_ex(hda_cad, nid, HDA_VERB_STD(HDA_VERB_GET_PARAMETERS, 0x0C), &okp);
        if (!okp) continue;
        if (hda_pin_presence_trigger(pcaps)) {
            hda_cmd(hda_cad, nid, hda_verb_set_pin_sense(nid, 0));
            spin(200);
        }
        bool oks = false;
        uint32_t sense = hda_cmd_ex(hda_cad, nid, hda_verb_get_pin_sense(nid), &oks);
        if (!oks) continue;
        bool present = hda_pin_present(sense);
        hda_pins[i].present = present;
        hda_pins[i].unconnected = !present;
    }
}
/* Restart the HDA stream after USB audio hands the output back: reset the
 * ring bookkeeping and DMA, enable the remembered pin and refill. */
static void hda_resume(void)
{
    if (dev != DEV_HDA || !sd || !hda) return;
    uint32_t f = irq_save();
    timer_tick_hook = NULL;                    /* no refill while the stream is rebuilt */
    irq_restore(f);
    uint16_t fmt = hda_fmt_word((int)out_rate, hda_bits);
    for (int k = 0; k < hda_ndacs; k++) hda_cmd(hda_cad, hda_dacs[k], HDA_VERB_EXT(0x2, fmt));
    ring_bps = hda_bits == 8 ? 1 : hda_bits == 16 ? 2 : 4;
    memset(ring, ring_bps == 1 ? 0x80 : 0, RING_ALLOC);
    next_fill = 0; last_cur = -1; est_set = false; last_lp = last_pb = ~0u;
    hda_stream_start(fmt);
    int pin = hda_selected_pin > 0 ? hda_selected_pin : (hda_npins ? hda_pins[0].nid : -1);
    hda_apply_pin_selection(pin);
    f = irq_save(); refill(); irq_restore(f);
    timer_tick_hook = audio_tick;
}
static void ep_add(const char *name, int kind, int pin, int devtype)
{
    if (neps >= MAX_EP || !name || !name[0]) return;
    strlcpy(eps[neps].name, name, sizeof eps[neps].name);
    eps[neps].kind = kind; eps[neps].pin = pin; eps[neps].devtype = devtype;
    neps++;
}
/* Rebuild the playback endpoint list whenever the output or the USB device
 * changes: the card's pins, the USB device, and the soft controller's jacks. */
/* ---- USB audio state (kept above the endpoint helpers) ---- */
static bool usb_card;
static int usb_card_rate;
static char usb_card_name[80];
static bool usb_seen;                         /* a USB audio device was found but cannot play yet */
static char usb_seen_name[80];
static int dev_other;                         /* the card USB audio took over from */
static int other_rate;
static char other_name[80];
static char audio_want_key[24];               /* saved device key, re-applied on hotplug */
static bool usb_user_pick;                    /* the user explicitly chose USB this session */

static void eps_build(void)
{
    neps = 0;
    if (dev == DEV_USB) ep_add(devname, EP_USB, 0, 0);
    if (dev == DEV_HDA || (dev == DEV_USB && dev_other == DEV_HDA)) {
        for (int i = 0; i < hda_npins; i++) {
            char label[80];
            pin_full_label(label, sizeof label, hda_pins[i].devtype,
                           hda_pins[i].digital, hda_pins[i].unconnected);
            ep_add(label, EP_HDA, hda_pins[i].nid, hda_pins[i].devtype);
        }
    }
    if (dev == DEV_USB) {
        if (vhda.on) {
            ep_add("Line out (virtual)", EP_VJACK, 3, 0);
            ep_add("Speakers (virtual)", EP_VJACK, 4, 1);
            ep_add("Headphones (virtual)", EP_VJACK, 5, 2);
        } else if (dev_other && dev_other != DEV_HDA && other_name[0]) {
            ep_add(other_name, EP_CARD, 0, 0);
        }
    } else if (dev != DEV_HDA && dev != DEV_NONE) {
        ep_add(devname, EP_CARD, 0, 0);
    }
    if (usb_card && dev != DEV_USB && usb_card_name[0]) ep_add(usb_card_name, EP_USB, 0, 0);
    else if (usb_seen && dev != DEV_USB && usb_seen_name[0]) ep_add(usb_seen_name, EP_USB_IDLE, 0, 0);
    if (!neps && dev != DEV_NONE) ep_add(devname, EP_CARD, 0, 0);
    if (ep_sel < 0 || ep_sel >= neps) ep_sel = 0;
}
int audio_device_count(void) { return neps; }
const char *audio_device_entry(int i) { return i >= 0 && i < neps ? eps[i].name : ""; }
bool audio_device_is_idle(int i) { return i >= 0 && i < neps && eps[i].kind == EP_USB_IDLE; }
int audio_device_active(void) { return ep_sel < neps ? ep_sel : 0; }
static int ep_find(int kind, int pin)
{
    for (int i = 0; i < neps; i++)
        if (eps[i].kind == kind && (pin < 0 || eps[i].pin == pin)) return i;
    return -1;
}
void audio_device_select(int i)
{
    if (i < 0 || i >= neps) return;
    int kind = eps[i].kind, pin = eps[i].pin;
    if (kind == EP_USB_IDLE) {                 /* found but not playing: ask the USB task to try */
        usb_user_pick = true;
        usb_audio_retry();
        klog("audio: trying the USB audio device again");
        return;
    }
    if (kind == EP_USB && dev != DEV_USB && usb_card) {
        bool was_hda = dev == DEV_HDA;
        if (dev) { dev_other = dev; other_rate = out_rate; strlcpy(other_name, devname, sizeof other_name); }
        uint32_t f = irq_save();
        timer_tick_hook = NULL;                            /* stop HDA refills before changing dev */
        dev = DEV_USB;
        irq_restore(f);
        usb_user_pick = true;
        off_reason[0] = 0;
        out_rate = usb_card_rate;
        strlcpy(devname, usb_card_name, sizeof devname);
        if (was_hda) {
            R8(sd) &= ~2;                                  /* stop the HDA stream while USB plays */
            for (int t = 0; t < 1000 && (R8(sd) & 2); t++) spin(1);
            hda_apply_pin_selection(-1);                   /* disable HDA pins, remember selection */
        }
        eps_build();
        int ni = ep_find(EP_USB, -1);
        ep_sel = ni >= 0 ? ni : 0;
        strlcpy(audio_want_key, audio_device_key(), sizeof audio_want_key);
        klog("audio: output switched to %s", devname);
        return;
    }
    if (kind != EP_USB && dev == DEV_USB && dev_other) {
        int want_kind = kind, want_pin = pin;
        dev = dev_other;
        out_rate = other_rate;
        strlcpy(devname, other_name, sizeof devname);
        dev_other = 0;
        usb_user_pick = false;
        off_reason[0] = 0;
        eps_build();
        int ni = ep_find(want_kind, want_pin);
        if (ni < 0) ni = 0;
        ep_sel = ni;
        if (dev == DEV_HDA) {
            if (eps[ni].kind == EP_HDA && eps[ni].pin > 0) hda_apply_pin_selection(eps[ni].pin);
            hda_resume();                                  /* restart DMA, enable pin, reset ring */
        } else {
            uint32_t f = irq_save(); refill(); irq_restore(f);
            timer_tick_hook = audio_tick;
        }
        if (vhda.on && eps[ni].kind == EP_VJACK) vhda.pin = eps[ni].pin;
        strlcpy(audio_want_key, audio_device_key(), sizeof audio_want_key);
        klog("audio: output switched back to %s", devname);
        return;
    }
    if (dev == DEV_USB && kind != EP_USB && kind != EP_VJACK) return;
    ep_sel = i;
    if (kind != EP_VJACK) usb_user_pick = false;
    off_reason[0] = 0;
    if (dev == DEV_HDA) {
        if (kind == EP_HDA) {
            hda_apply_pin_selection(pin);
            hda_resume();                                  /* also re-enables a card disabled earlier */
        } else hda_apply_pin_selection(-1);
    }
    if (vhda.on && kind == EP_VJACK) vhda.pin = pin;
    strlcpy(audio_want_key, audio_device_key(), sizeof audio_want_key);
    klog("audio: playback device is %s", eps[i].name);
}

void audio_usb_seen(const char *name)
{
    usb_seen = true;
    strlcpy(usb_seen_name, name && name[0] ? name : "USB Audio (not playing)", sizeof usb_seen_name);
    if (dev != DEV_USB) eps_build();
}
void audio_usb_ready(int rate, const char *name)
{
    usb_card = true;
    usb_seen = false;
    usb_card_rate = rate;
    strlcpy(usb_card_name, name, sizeof usb_card_name);
    if (audio_probing) return;                /* audio_init() will pick the output when it finishes */
    if (dev == DEV_HDA) {
        klog("audio: USB audio available; HD Audio stays the output");
        eps_build();
        if (usb_user_pick) {
            int ni = ep_find(EP_USB, -1);
            if (ni >= 0) audio_device_select(ni);
        }
        return;
    }
    if (dev == DEV_USB) {                     /* the stream started again in another format */
        out_rate = rate;
        strlcpy(devname, name, sizeof devname);
        if (probed && !card_found) vhda_start(rate);
        eps_build();
        return;
    }
    if (dev) {                                /* a card was playing: keep it for later */
        dev_other = dev;
        other_rate = out_rate;
        strlcpy(other_name, devname, sizeof other_name);
    }
    uint32_t f = irq_save();
    timer_tick_hook = NULL;                   /* the packets pace the mixer */
    dev = DEV_USB;
    irq_restore(f);
    off_reason[0] = 0;
    out_rate = rate;
    strlcpy(devname, name, sizeof devname);
    klog("audio: output is %s, %d Hz", name, rate);
    if (probed && !card_found) vhda_start(rate);
    eps_build();
}
void audio_usb_gone(void)
{
    usb_card = false;
    usb_seen = false;
    usb_card_name[0] = 0;
    usb_seen_name[0] = 0;
    int restored_pin = -1;
    if (dev == DEV_USB) {
        if (dev_other) {
            dev = dev_other;
            out_rate = other_rate;
            strlcpy(devname, other_name, sizeof devname);
            dev_other = 0;
            usb_user_pick = false;
            off_reason[0] = 0;
            if (dev == DEV_HDA) {
                restored_pin = hda_selected_pin > 0 ? hda_selected_pin : (hda_npins ? hda_pins[0].nid : -1);
                hda_apply_pin_selection(restored_pin);
                hda_resume();
            } else {
                uint32_t f = irq_save(); refill(); irq_restore(f);
                timer_tick_hook = audio_tick;
            }
            klog("audio: output is back to %s", devname);
        } else {
            dev = DEV_NONE;
            strlcpy(devname, "No sound device", sizeof devname);
            vhda_stop();
            klog("audio: the USB audio device was unplugged; no sound device now");
        }
    }
    eps_build();
    if (dev == DEV_HDA && restored_pin > 0) {
        for (int i = 0; i < neps; i++)
            if (eps[i].kind == EP_HDA && eps[i].pin == restored_pin) { ep_sel = i; break; }
    }
    if (dev != DEV_USB && dev != DEV_NONE) strlcpy(audio_want_key, audio_device_key(), sizeof audio_want_key);
}
int audio_usb_pull(int16_t *out, int frames)
{
    if (frames <= 0 || !out) return 0;
    if (frames > BUFFRAMES) frames = BUFFRAMES;
    uint32_t f = irq_save();
    if (dev == DEV_USB) mix_into(out, frames);
    else memset(out, 0, (size_t)frames * 4);  /* HD Audio is the output; keep the USB stream silent */
    if (vhda.on) vhda.frames += frames;       /* the virtual controller's stream ran */
    irq_restore(f);
    return frames;
}

void audio_disable(const char *why) {
    timer_tick_hook = NULL;
    if (dev == DEV_ES1370 || dev == DEV_ES1371) outl(es_io + ES_CTRL, es_ctrl);   /* DAC2 off */
    else if (dev == DEV_HDA) R8(sd) &= ~2;
    else if (dev == DEV_AC97) outb(nabm + 0x1B, 0);
    strlcpy(off_reason, why, sizeof off_reason);
    for (int v = 0; v < NVOICE; v++) voices[v].active = false;
    klog("audio: sound switched off: %s", why);
}
static bool hda_match(const pci_dev_t *p) { return p->cls == 0x04 && p->sub == 0x03; }
static bool es1370_match(const pci_dev_t *p) { return p->vendor == 0x1274 && p->device == 0x5000; }
static bool es1371_match(const pci_dev_t *p) { return (p->vendor == 0x1274 && (p->device == 0x1371 || p->device == 0x5880)) || (p->vendor == 0x1102 && p->device == 0x8938); }
static bool ac97_match(const pci_dev_t *p) { return p->cls == 0x04 && p->sub == 0x01 && !es1370_match(p) && !es1371_match(p) && !via_match(p) && !cm_match(p); }
DRIVER_PCI(drv_hda, "hdaudio", "High Definition Audio (Intel, AMD, NVIDIA, VIA, SiS)", DC_SOUND, hda_match);
DRIVER_PCI(drv_ac97, "ac97", "AC'97 audio (Intel ICH, nVidia, AMD, SiS)", DC_SOUND, ac97_match);
DRIVER_PCI(drv_es1370, "es1370", "Ensoniq AudioPCI ES1370", DC_SOUND, es1370_match);
DRIVER_PCI(drv_es1371, "es1371", "Ensoniq/Creative AudioPCI ES1371, ES1373", DC_SOUND, es1371_match);
DRIVER_PCI(drv_via, "viaac97", "VIA VT82C686 and VT8233-VT8251 AC'97 audio", DC_SOUND, via_match);
DRIVER_PCI(drv_cmi, "cmpci", "C-Media CMI8738 and CMI8338 PCI audio", DC_SOUND, cm_match);
DRIVER_PCI(drv_vsnd, "viosnd", "VirtIO sound device", DC_SOUND, vsnd_match);

void audio_init(void) {
    pci_dev_t *devs; int n = pci_list(&devs);
    /* Every controller in this file addresses its buffers with 32-bit DMA
     * addresses (the ring itself for the older cards, BDL entries for HDA).
     * Allocate low so a machine with more than 4 GiB RAM never hands them a
     * buffer the device cannot reach. */
    ring = kmalloc_aligned_low(RING_ALLOC, 128);
    if (!ring) ring = kmalloc_aligned(RING_ALLOC, 128);
    if (!ring) { klog("audio: no memory for the mixer ring"); return; }
    memset(ring, 0, RING_ALLOC);
    ring_bps = 2;
    /* Probe the PCI cards even when a USB audio device is already playing, so
     * that the card is there to go back to when the USB one is unplugged. */
    audio_probing = true;
    bool usb_was = dev == DEV_USB;
    if (usb_was) dev = DEV_NONE;
    out_rate = 48000;                             /* reset the rate left by an early USB stream */
    pci_dev_t *hda_digital = NULL;
    bool physical = false;
    /* Motherboard HDA controllers (Intel/AMD/VIA/SiS) are normally on bus 0;
     * GPUs with display audio sit above it. Try bus 0 first, and try every
     * controller for an analog codec before settling for HDMI/DP audio. */
    for (int pass = 0; pass < 2 && !dev; pass++)
        for (int i = 0; i < n && !dev; i++) {
            pci_dev_t *d = &devs[i];
            if (!hda_match(d)) continue;
            if ((d->bus == 0) != (pass == 0)) continue;
            if (!hda_init(d)) continue;
            if (!hda_probe_digital) {
                dev = DEV_HDA; physical = true;
                dev_claim(d, &drv_hda, "High Definition Audio controller");
            } else if (!hda_digital) hda_digital = d;      /* keep as fallback, keep looking for analog */
        }
    for (int i = 0; i < n && !dev; i++) {
        pci_dev_t *d = &devs[i];
        if (es1370_match(d)) { if (es1370_init(d)) { dev = DEV_ES1370; physical = true; dev_claim(d, &drv_es1370, "Ensoniq AudioPCI (ES1370)"); } }
        else if (es1371_match(d)) { if (es1371_init(d)) { dev = DEV_ES1371; physical = true; dev_claim(d, &drv_es1371, "Creative AudioPCI (ES1371/ES1373)"); } }
        else if (ac97_match(d) && ac97_init(d)) { dev = DEV_AC97; physical = true; dev_claim(d, &drv_ac97, "AC'97 audio controller"); }
        else if (via_match(d) && via_init(d)) { dev = DEV_VIA; physical = true; dev_claim(d, &drv_via, devname); }
        else if (cm_match(d) && cm_init(d)) { dev = DEV_CMI; physical = true; dev_claim(d, &drv_cmi, devname); }
        else if (vsnd_match(d) && vsnd_init(d)) { dev = DEV_VIRTIO; physical = true; dev_claim(d, &drv_vsnd, devname); }
    }
    if (!dev && sb16_init()) { dev = DEV_SB16; physical = true; }   /* ISA: probed last */
    if (!dev && wss_init()) { dev = DEV_WSS; physical = true; }
    /* A USB device that was already playing stays the active output when a
     * non-HDA card turns up; the card remains selectable in the Sound page. */
    if (usb_was && dev != DEV_NONE && dev != DEV_HDA) {
        dev_other = dev; other_rate = out_rate; strlcpy(other_name, devname, sizeof other_name);
        dev = DEV_USB; out_rate = usb_card_rate; strlcpy(devname, usb_card_name, sizeof devname);
    } else if (!dev && usb_card) {
        dev = DEV_USB; out_rate = usb_card_rate; strlcpy(devname, usb_card_name, sizeof devname);
    }
    /* If nothing physical was found, wait for USB audio (up to 4 seconds):
     * USB enumeration is asynchronous and may finish after the PCI scan. */
    if (!dev && !physical && !hda_digital) {
        klog("audio: no PCI sound card; waiting for USB audio...");
        for (int i = 0; i < 40 && !usb_card; i++) { sleep_ms(100); }
        if (usb_card) {
            dev = DEV_USB; out_rate = usb_card_rate; strlcpy(devname, usb_card_name, sizeof devname);
            klog("audio: USB audio detected: %s", devname);
        }
    }
    /* Settle for HDMI/DP audio only after analog PCI, ISA and USB options. */
    if (!dev && hda_digital) {
        if (hda_init(hda_digital)) {
            dev = DEV_HDA; physical = true;
            dev_claim(hda_digital, &drv_hda, "High Definition Audio controller");
        }
    }
    card_found = physical;
    probed = true;
    audio_probing = false;
    if (!dev) { klog("audio: no supported sound device (HD Audio, AC'97, VIA, C-Media, AudioPCI, VirtIO, Sound Blaster 16, Windows Sound System or USB audio)"); return; }
    if (dev == DEV_USB && !card_found) vhda_start(out_rate);
    else vhda_stop();
    eps_build();
    klog("audio: selected output %s (%d Hz)", devname, (int)out_rate);
    next_fill = 0;
    {   /* Measure TSC per millisecond over the timer's own elapsed time: the
         * 20 ms sleep can overshoot while boot_io_active (slow framebuffer /
         * boot animator), which would overestimate tsc_per_ms and make the
         * IRQ CPU budget check above far too lax. */
        uint32_t t0 = timer_ticks();
        uint64_t a = rdtsc();
        sleep_ms(20);
        uint32_t dt = timer_ticks() - t0;
        tsc_per_ms = (rdtsc() - a) / (dt ? dt : 20);
        budget_start = rdtsc();
    }
    if (dev != DEV_USB) {
        uint32_t f = irq_save(); refill(); irq_restore(f);
    }
    timer_tick_hook = (dev == DEV_USB) ? NULL : audio_tick;   /* USB audio is paced by its packets */
    /* A card that takes its settings but never plays (VMware's Ensoniq AudioPCI does this on some
     * hosts): check that the playback position moves, and if it does not, say what to change.
     * HD Audio is the card this OS is made for. */
    if (dev != DEV_HDA && dev != DEV_USB) {
        uint32_t f = irq_save(); int a = cur_position(); irq_restore(f);
        sleep_ms(120);
        f = irq_save(); int b = cur_position(); irq_restore(f);
        if (a >= 0 && a == b) {
            snprintf(audio_hint_text, sizeof audio_hint_text,
                     "%s is not playing. HD Audio works best: in VMware set the guest OS to Windows 7 or later, or add sound.virtualDev = \"hdaudio\" to the .vmx; in VirtualBox choose Intel HD Audio.", devname);
            klog("audio: %s", audio_hint_text);
        } else if (dev == DEV_ES1371)
            /* VMware's Ensoniq can take the sound and still play nothing on some hosts, so the
             * check above cannot tell: say how to switch to HD Audio every time */
            snprintf(audio_hint_text, sizeof audio_hint_text,
                     "This virtual machine gives " OS_NAME " an Ensoniq AudioPCI sound card, which plays silence on many VMware hosts. "
                     "Use HD Audio instead: shut down, then add sound.virtualDev = \"hdaudio\" to the .vmx (or set the guest OS to Windows 7 or later).");
        else if (dev == DEV_ES1370)
            snprintf(audio_hint_text, sizeof audio_hint_text, "Using %s. Intel HD Audio is the recommended sound card for virtual machines.", devname);
    }
}
const char *audio_hint(void) { return audio_hint_text; }
/* Some device names already carry the rate (the USB audio one does), so the
 * status lines do not append it twice. */
static bool name_has_rate(const char *s)
{
    for (; s[0]; s++) if (s[0] == 'H' && s[1] == 'z') return true;
    return false;
}
/* One line for the log-on screen: the sound device that is playing, or the
 * audio hardware that was found and why it is not. */
const char *audio_summary(void)
{
    static char out[240];
    if (dev) {
        int len = snprintf(out, sizeof out, "Sound: %s", devname);
        if (!name_has_rate(devname)) len += snprintf(out + len, sizeof out - len, ", %u Hz", out_rate);
        if (vhda.on) len += snprintf(out + len, sizeof out - len, ", virtual HDA");
        /* Also say what the onboard codec search found: a USB device can be
         * playing while the line-out jack's codec is still missing. */
        if (hda_why[0]) snprintf(out + len, sizeof out - len, " (onboard: %s)", hda_why);
        return out;
    }
    int len = snprintf(out, sizeof out, "Sound: no device");
    pci_dev_t *devs; int n = pci_list(&devs);
    for (int i = 0; i < n && len + 30 < (int)sizeof out; i++) {
        if (devs[i].cls != 0x04) continue;
        len += snprintf(out + len, sizeof out - len, ", %04x:%04x %s", devs[i].vendor, devs[i].device,
                        devs[i].sub == 0x03 ? "HDA" : devs[i].sub == 0x01 ? "AC97" : "audio");
    }
    if (hda_why[0]) snprintf(out + len, sizeof out - len, " (%s)", hda_why);
    return out;
}
/* what the driver found and whether the card is really playing (for the "sndinfo" command) */
static int put_devices(char *buf, int cap, int off)
{
    if (neps <= 0) return off;
    off += snprintf(buf + off, cap - off, "Playback devices (%d):\n", neps);
    for (int i = 0; i < neps && off + 80 < cap; i++)
        off += snprintf(buf + off, cap - off, "  %c %s%s\n", i == ep_sel ? '*' : ' ', eps[i].name, i == ep_sel ? "  (selected)" : "");
    return off;
}
void audio_diag(char *buf, int cap) {
    if (!dev) { snprintf(buf, cap, "No sound device found (supported: HD Audio, AC'97, Ensoniq AudioPCI, Sound Blaster 16, USB audio).\n"); return; }
    if (dev == DEV_USB) {
        char v[200], hdr[96];
        char *u = kmalloc(4096);                 /* the interface dump can be a few KB */
        if (u) usb_audio_diag(u, 4096);
        if (name_has_rate(devname)) snprintf(hdr, sizeof hdr, "%s", devname);
        else snprintf(hdr, sizeof hdr, "%s, %d Hz", devname, out_rate);
        if (vhda.on) snprintf(v, sizeof v, "HDA controller: virtual (software), codec %d, AFG %d, DAC %d, pin %d\n%u frames through the stream\n", vhda.codec, vhda.afg, vhda.dac, vhda.pin, vhda.frames);
        else v[0] = 0;
        int len = snprintf(buf, cap, "%s\n", hdr);
        len = put_devices(buf, cap, len);
        snprintf(buf + len, cap - len, "%s%sVolume %d%s\n", v, u ? u : "", audio_volume,
                 audio_muted ? " (muted)" : "");
        kfree(u);
        return;
    }
    if (off_reason[0]) {
        snprintf(buf, cap, "%s\nSound is switched off: %s.\n%u end-of-count acks, %u restarts\n", devname, off_reason, es_acks, es_restarts);
        return;
    }
    char r0[160] = "", r1[160] = "";
    uint32_t f = irq_save(); int a = cur_position(); irq_restore(f);
    if (dev == DEV_HDA) hda_regs(r0, sizeof r0);
    else if (dev == DEV_ES1370 || dev == DEV_ES1371) snprintf(r0, sizeof r0, "CTRL %08x STATUS %08x SCTRL %08x frame %08x\n", inl(es_io + ES_CTRL), inl(es_io + ES_STATUS), inl(es_io + ES_SCTRL), es_raw);
    sleep_ms(60);
    f = irq_save(); int b = cur_position(); irq_restore(f);
    if (dev == DEV_HDA) hda_regs(r1, sizeof r1);
    else if (dev == DEV_ES1370 || dev == DEV_ES1371) snprintf(r1, sizeof r1, "CTRL %08x STATUS %08x SCTRL %08x frame %08x\n%u end-of-count acks, %u restarts\n", inl(es_io + ES_CTRL), inl(es_io + ES_STATUS), inl(es_io + ES_SCTRL), es_raw, es_acks, es_restarts);
    const char *st = a < 0 || b < 0 ? "UNREADABLE (using the timer estimate)" : a != b ? "advancing" : "NOT advancing (the card is not playing)";
    int len = snprintf(buf, cap, "%s, %d Hz\n", devname, out_rate);
    len = put_devices(buf, cap, len);
    len += snprintf(buf + len, cap - len, "%s%s%sPlayback position: %s (buffer %d -> %d)\n%u underruns, %u unusable position readings\nVolume %d%s\n",
             dev == DEV_HDA ? hda_diag : "", r0, r1, st, a, b, underruns, bad_positions, audio_volume, audio_muted ? " (muted)" : "");
    if (len < 0) len = 0;
    if (len >= cap) len = cap - 1;
    /* Another card is the output, but a USB audio device was seen: dump its
     * configuration too, so a device stuck on class 1 can be read from sndinfo. */
    if (usb_audio_any() && len + 1 < cap) {
        char *u = kmalloc(4096);
        if (u) { usb_audio_diag(u, 4096); snprintf(buf + len, cap - len, "%s", u); kfree(u); }
    }
}
bool audio_present(void) { return dev != DEV_NONE; }
/* Refresh detection after a hot-plug or a user request.  A controller that
 * was not present at boot needs a full driver init, which is only safe at
 * startup; this rebuilds the endpoint list and lets the Sound page show what
 * the bus scan found now. */
void audio_realtek_manual(bool on) { usb_audio_realtek_manual(on); }
void audio_rescan(void) {
    pci_rescan();
    usb_audio_retry();                          /* a USB device found but not started gets another try */
    hda_refresh_presence();                     /* pick up a jack plugged in after boot */
    if (dev) { eps_build(); return; }
    /* Nothing was found at boot: free the mixer ring and probe again, so a
     * card that was disabled or not ready then can still be picked up. */
    if (ring && ring != (int16_t *)(uintptr_t)ISA_DMA_AREA) { kfree_aligned(ring); ring = NULL; }
    wss = 0;
    audio_init();
}
const char *audio_device_name(void) { return neps ? eps[ep_sel].name : devname; }
const char *audio_controller_name(void) {
    if (vhda.on) return "HDA (virtual)";
    int d = dev == DEV_USB && dev_other ? dev_other : dev;
    switch (d) {
    case DEV_HDA: return "HDA";
    case DEV_AC97: return "AC'97";
    case DEV_ES1370: case DEV_ES1371: return "AudioPCI";
    case DEV_SB16: return "Sound Blaster 16";
    case DEV_WSS: return "Windows Sound System";
    case DEV_VIA: return "VIA AC'97";
    case DEV_CMI: return "C-Media";
    case DEV_VIRTIO: return "VirtIO Sound";
    case DEV_USB: return "USB audio";
    default: return "";
    }
}
int audio_play_volume(const sound_t *s, int volume) {
    if (!dev || off_reason[0] || !s || !s->frames) return -1;
    uint32_t f = irq_save();
    int v = 0;
    while (v < NVOICE && voices[v].active) v++;
    if (v == NVOICE) v = 0;                                          /* all busy: replace the first */
    voices[v].s = s; voices[v].pos = 0; voices[v].paused = false; voices[v].active = true;
    voices[v].gain = CLAMP(volume, 0, 100);
    irq_restore(f);
    return v;
}
int audio_play(const sound_t *s) { return audio_play_volume(s, 100); }
void audio_voice_volume(int v, const sound_t *s, int volume) {
    if (!s || v < 0 || v >= NVOICE || voices[v].s != s) return;
    uint32_t f = irq_save();
    voices[v].gain = CLAMP(volume, 0, 100);
    irq_restore(f);
}
void audio_stop_all(void) { uint32_t f = irq_save(); for (int v = 0; v < NVOICE; v++) voices[v].active = false; irq_restore(f); }
bool audio_busy(void) { for (int v = 0; v < NVOICE; v++) if (voices[v].active) return true; return false; }
int audio_rate(void) { return (int)out_rate; }
bool audio_voice_active(int v, const sound_t *s) { return v >= 0 && v < NVOICE && voices[v].active && voices[v].s == s; }
/* Media-player controls for one voice. The mixer runs LEAD buffers ahead of the
 * speaker, so the frame being heard is about that much behind `pos`. */
static bool voice_ok(int v, const sound_t *s) { return v >= 0 && v < NVOICE && voices[v].s == s && s; }
uint32_t audio_voice_position(int v, const sound_t *s) {
    if (!voice_ok(v, s)) return 0;
    if (!voices[v].active) return s->frames;
    uint32_t ahead = voices[v].paused ? 0 : (dev == DEV_VIRTIO ? 4 : LEAD) * BUFFRAMES;
    return voices[v].pos > ahead ? voices[v].pos - ahead : 0;
}
void audio_voice_seek(int v, const sound_t *s, uint32_t frame) {
    if (!voice_ok(v, s)) return;
    uint32_t f = irq_save();
    voices[v].pos = frame < s->frames ? frame : s->frames;
    irq_restore(f);
}
void audio_voice_pause(int v, const sound_t *s, bool paused) {
    if (!voice_ok(v, s) || !voices[v].active) return;
    uint32_t f = irq_save();
    if (paused && !voices[v].paused) {                          /* rewind what was mixed ahead */
        uint32_t ahead = (dev == DEV_VIRTIO ? 4 : LEAD) * BUFFRAMES;
        voices[v].pos = voices[v].pos > ahead ? voices[v].pos - ahead : 0;
    }
    voices[v].paused = paused;
    irq_restore(f);
}
void audio_voice_stop(int v, const sound_t *s) {
    if (!voice_ok(v, s)) return;
    uint32_t f = irq_save(); voices[v].active = false; voices[v].paused = false; irq_restore(f);
}

/* ======================= sound files ======================= */
void sound_free(sound_t *s) {
    if (!s) return;
    /* A game window may close while a short effect or its music loop is still
     * queued in the mixer: silence every voice that references this buffer
     * before releasing it, so the audio interrupt can never touch freed memory. */
    uint32_t f = irq_save();
    for (int v = 0; v < NVOICE; v++)
        if (voices[v].s == s) { voices[v].active = false; voices[v].paused = false; voices[v].s = NULL; }
    irq_restore(f);
    kfree(s->pcm);
    kfree(s);
}

/* A sound file in any format the media decoders read (WAV, AIFF and .au through
 * rust/src/pcm.rs; the system sounds are FLAC, a sixth of the WAV size): decoded whole,
 * then resampled to the mixer's rate. */
#include "mediadec.h"
sound_t *sound_load(const uint8_t *d, uint32_t n, const char *ext, char *err, int errcap) {
    mdec_info_t info;
    mdec_t *m = mdec_open(d, n, ext, &info, err, errcap);
    if (!m) return NULL;
    uint32_t cap = 0, frames = 0; int16_t *src = NULL;
    for (;;) {
        if (frames + 4096 > cap) {
            uint32_t nc = cap ? cap * 2 : 65536;
            int16_t *ns = krealloc(src, (size_t)nc * 4);
            if (!ns) { kfree(src); mdec_close(m); snprintf(err, errcap, "not enough memory"); return NULL; }
            src = ns; cap = nc;
        }
        int k = mdec_read(m, src + frames * 2, 4096);
        if (k <= 0) break;
        frames += k;
    }
    mdec_close(m);
    int rate = info.rate;
    if (!frames || rate < 4000 || rate > 192000) { kfree(src); snprintf(err, errcap, "no audio"); return NULL; }
    uint32_t out_frames = (uint32_t)((uint64_t)frames * RATE / rate);
    sound_t *s = kzalloc(sizeof *s);
    if (s) s->pcm = kmalloc((size_t)out_frames * 4 + 4);
    if (!s || !s->pcm) { kfree(s); kfree(src); snprintf(err, errcap, "not enough memory"); return NULL; }
    s->frames = out_frames;
    uint64_t step = ((uint64_t)rate << 16) / RATE, pos = 0;
    for (uint32_t i = 0; i < out_frames; i++, pos += step) {
        uint32_t f = pos >> 16, fr = pos & 0xFFFF, f2 = f + 1 < frames ? f + 1 : f;
        for (int c = 0; c < 2; c++) {
            int a = src[f * 2 + c], b = src[f2 * 2 + c];
            s->pcm[i * 2 + c] = a + (int)(((int64_t)(b - a) * fr) >> 16);
        }
    }
    kfree(src);
    return s;
}


/* ======================= files ======================= */
#include "fs.h"
bool system_sounds = true;
typedef struct { char path[160]; uint32_t size; sound_t *s; uint32_t used, rate; } cache_t;
static cache_t cache[4];
bool audio_play_file(const char *path, char *err, int errcap) {
    if (!dev) { snprintf(err, errcap, "no sound device"); return false; }
    vnode_t *n = vfs_resolve(path, NULL);
    if (!n || n->dir) { snprintf(err, errcap, "file not found"); return false; }
    char full[160]; vfs_path(n, full, sizeof full);
    cache_t *c = NULL;
    /* a sound is resampled to the mixer's rate when it is loaded: one loaded at
     * another rate (before the default format changed) is loaded again */
    for (int i = 0; i < 4; i++) if (cache[i].s && !strcasecmp(cache[i].path, full) && cache[i].size == n->size) c = &cache[i];
    if (c && c->rate != RATE) {
        uint32_t f = irq_save();
        for (int v = 0; v < NVOICE; v++) if (voices[v].s == c->s) voices[v].active = false;
        irq_restore(f);
        sound_free(c->s); c->s = NULL; c = NULL;
    }
    if (!c) {
        sound_t *s = sound_load(n->data, n->size, vfs_ext(n->name), err, errcap);
        if (!s) { klog("audio: %s: %s", full, err); return false; }
        int lru = 0; for (int i = 1; i < 4; i++) if (cache[i].used < cache[lru].used) lru = i;
        c = &cache[lru];
        if (c->s) {                                       /* evict: make sure nothing still plays it */
            uint32_t f = irq_save();
            for (int v = 0; v < NVOICE; v++) if (voices[v].s == c->s) voices[v].active = false;
            irq_restore(f);
            sound_free(c->s);
        }
        strlcpy(c->path, full, sizeof c->path); c->size = n->size; c->s = s; c->rate = RATE;
    }
    c->used = timer_ticks();
    return audio_play(c->s) >= 0;
}
void audio_wait(uint32_t max_ms) {
    uint32_t t0 = timer_ticks();
    bool any = audio_busy();
    while (audio_busy() && timer_ticks() - t0 < max_ms) task_sleep(20);
    if (any) task_sleep(LEAD * BUFFRAMES * 1000 / RATE + 40);    /* let the buffered tail play out */
}

/* ======================= default format ======================= */
/* The Sound page's sample rate and bit depth. HD Audio and USB audio play them
 * where the hardware can (the nearest it can otherwise); the other cards have
 * one format, and keep it. The mixer runs at whatever rate the output plays. */
const int audio_fmt_rates[AUDIO_FMT_NRATES] = { 8000, 11025, 16000, 22050, 32000, 44100, 48000, 88200, 96000 };
const int audio_fmt_depths[AUDIO_FMT_NBITS] = { 8, 16, 24 };

/* the converters' supported rates (bits 0-11) and sizes (bits 16-20), from
 * parameter 0x0A, or the function group's for a converter without its own */
static uint32_t hda_pcm_caps(void)
{
    uint32_t caps = 0xFFFFFFFFu;
    for (int k = 0; k < hda_ndacs; k++) {
        uint32_t c = param(hda_cad, hda_dacs[k], 0x0A);
        if (!c || c == 0xFFFFFFFFu) c = param(hda_cad, hda_afg, 0x0A);
        if (c && c != 0xFFFFFFFFu) caps &= c;
    }
    if (caps == 0xFFFFFFFFu) caps = (1u << 6) | (1u << 17);   /* nothing readable: 48 kHz 16-bit */
    caps |= (1u << 6) | (1u << 17);                            /* every codec plays 48 kHz 16-bit */
    return caps;
}
static void hda_set_format(int rate, int bits)
{
    uint32_t caps = hda_pcm_caps();
    int r = 48000, bestd = -1;
    for (unsigned i = 0; i < ARRAY_LEN(hda_rates); i++) {
        if (!(caps & (1u << hda_rates[i].cap))) continue;
        int d = hda_rates[i].rate > rate ? hda_rates[i].rate - rate : rate - hda_rates[i].rate;
        if (bestd < 0 || d < bestd) { bestd = d; r = hda_rates[i].rate; }
    }
    int b = 16;
    if (bits == 24) b = (caps & (1u << 19)) ? 24 : (caps & (1u << 18)) ? 20 : 16;
    else if (bits == 8 && (caps & (1u << 16))) b = 8;
    bool active = dev == DEV_HDA;
    if (r == (active ? (int)out_rate : other_rate) && b == hda_bits) return;
    void (*hook)(uint32_t) = timer_tick_hook;
    if (active) timer_tick_hook = NULL;                       /* no refill while the stream is rebuilt */
    uint16_t fmt = hda_fmt_word(r, b);
    R8(sd) &= ~2;
    for (int i = 0; i < 1000 && (R8(sd) & 2); i++) spin(1);
    for (int k = 0; k < hda_ndacs; k++) hda_cmd(hda_cad, hda_dacs[k], HDA_VERB_EXT(0x2, fmt));
    ring_bps = b == 8 ? 1 : b == 16 ? 2 : 4;
    memset(ring, ring_bps == 1 ? 0x80 : 0, RING_ALLOC);
    next_fill = 0; last_cur = -1; est_set = false; last_lp = last_pb = ~0u;
    hda_bits = b;
    if (active) {
        hda_stream_start(fmt);
        if (hda_digital) hda_digital_start(hda_cad, false);
        else hda_apply_pin_selection(hda_selected_pin > 0 ? hda_selected_pin
                                                          : (hda_npins ? hda_pins[0].nid : -1));
        out_rate = (uint32_t)r;
        uint32_t f = irq_save(); refill(); irq_restore(f);
        timer_tick_hook = hook;
    } else {
        /* USB audio is the output: keep the card ready but leave its stream
         * stopped; hda_resume() starts it again when the output switches back. */
        other_rate = r;
    }
    klog("hda: stream format %04x: %d Hz, %d-bit", fmt, r, b);
}

void audio_format_apply(void)
{
    int rate = audio_fmt_rates[AUDIO_FMT_NRATES - 1], bits = 16;
    for (int i = 0; i < AUDIO_FMT_NRATES; i++) if (audio_fmt_rates[i] >= audio_fmt_rate) { rate = audio_fmt_rates[i]; break; }
    if (audio_fmt_bits == 8 || audio_fmt_bits == 24) bits = audio_fmt_bits;
    audio_fmt_rate = rate; audio_fmt_bits = bits;
    if (dev == DEV_HDA || (dev == DEV_USB && dev_other == DEV_HDA)) hda_set_format(rate, bits);
    usb_audio_set_format(rate, bits);
}
const char *audio_usb_problem(void) { return usb_card ? "" : usb_audio_problem(); }
void audio_format_current(int *rate, int *bits)
{
    int r = (int)out_rate, b = 16;
    if (dev == DEV_USB) usb_audio_format(&r, &b);
    else if (dev == DEV_HDA) b = hda_bits;
    if (rate) *rate = r;
    if (bits) *bits = b;
}
const char *audio_format_note(void)
{
    if (!dev) return "";
    if (dev == DEV_USB && usb_audio_format_pending()) return "The USB audio device is starting again in the new format...";
    int r, b;
    audio_format_current(&r, &b);
    if (r == audio_fmt_rate && b == audio_fmt_bits) return "";
    if (dev != DEV_HDA && dev != DEV_USB)
        snprintf(fmt_note, sizeof fmt_note, "This sound card plays only %d Hz, %d-bit.", r, b);
    else
        snprintf(fmt_note, sizeof fmt_note, "The device cannot play %d Hz, %d-bit: it plays the nearest format it has, %d Hz, %d-bit.",
                 audio_fmt_rate, audio_fmt_bits, r, b);
    return fmt_note;
}

/* The selected playback endpoint as a key that survives a restart (the names
 * carry the rate, which the default format changes): "usb", "hda:<pin>",
 * "jack:<pin>" or "card". */
const char *audio_device_key(void)
{
    static char k[24];
    if (!neps) return "";
    int i = audio_device_active();
    switch (eps[i].kind) {
    case EP_USB: return "usb";
    case EP_USB_IDLE: return "";               /* not a working output: never saved */
    case EP_HDA: snprintf(k, sizeof k, "hda:%d", eps[i].pin); return k;
    case EP_VJACK: snprintf(k, sizeof k, "jack:%d", eps[i].pin); return k;
    default: return "card";
    }
}
void audio_device_select_key(const char *key)
{
    if (!key || !key[0]) return;
    usb_user_pick = !strcmp(key, "usb");       /* an explicit saved choice */
    strlcpy(audio_want_key, key, sizeof audio_want_key);
    if (!neps) return;
    for (int i = 0; i < neps; i++) {
        bool m = false;
        switch (eps[i].kind) {
        case EP_USB: m = !strcmp(key, "usb"); break;
        case EP_USB_IDLE: break;               /* not a working output: skip */
        case EP_HDA: m = !strncmp(key, "hda:", 4) && atoi(key + 4) == eps[i].pin; break;
        case EP_VJACK: m = !strncmp(key, "jack:", 5) && atoi(key + 5) == eps[i].pin; break;
        default: m = !strcmp(key, "card"); break;
        }
        if (m) { audio_device_select(i); return; }
    }
}
