/* USB audio: read a device's configuration descriptor to find the playback
 * path it offers. This is only the descriptor work (no hardware), so the same
 * code is checked on the build machine. Written in Rust (rust/src/usbdesc.rs).
 *
 * A class 1 device lists its sample rates in the streaming interface's format
 * type I descriptor, and the rate is set on the endpoint. A class 2 device has
 * no list there: its clock source entity (an output terminal points at it)
 * carries the rate, and the rate is set on that entity. */
#ifndef UAC_H
#define UAC_H
#include "types.h"

/* The USB Audio class a configuration speaks, and how the detector decided (so
 * the Sound page can say why). Linux reads the AudioStreaming interface's
 * bInterfaceProtocol; the AudioControl header's bcdADC and the descriptor
 * shapes are the cross-checks. */
#define UAC_VER_NONE 0
#define UAC_VER_1    1
#define UAC_VER_2    2
#define UAC_VER_3    3
#define UAC_FROM_NONE     0
#define UAC_FROM_PROTOCOL 1   /* the AudioStreaming bInterfaceProtocol */
#define UAC_FROM_HEADER   2   /* the AudioControl header's bcdADC */
#define UAC_FROM_SHAPE    3   /* the class-specific descriptor lengths */

typedef struct {
    int ac;                 /* the audio control interface number */
    int stream;             /* the streaming interface number */
    int alt;                /* its alternate setting with the stream */
    int ep;                 /* isochronous OUT endpoint number */
    int maxpkt, interval;   /* its descriptor's packet size and bInterval */
    int rate;               /* from the class 1 format descriptor, 0 for class 2 */
    int channels;           /* bNrChannels */
    int frame_bytes;        /* bytes per sample (bSubframeSize) */
    int clock, link;        /* class 2: clock source to set, terminal it feeds */
    bool class2;            /* the rate is set on the clock source, not the format */
    bool assumed;           /* the format was not readable: assumed stereo 16-bit */
    int bits;               /* bBitResolution: bits used of each sample */
    bool pcm8;              /* 8-bit samples are unsigned (PCM8), not signed PCM */
    int version;            /* USB Audio class: UAC_VER_1, UAC_VER_2 or UAC_VER_3 */
    int vfrom;              /* how it was detected: UAC_FROM_* */
    int clock_sel;          /* class 2: clock selector entity on the path, 0 if none */
    int clock_npins;        /* number of inputs of that selector (0..8) */
    int clock_src[8];       /* clock source id reached from selector input 1..n */
} uac_fmt_t;

static inline const char *uac_version_name(int v)
{
    return v == UAC_VER_3 ? "3.0" : v == UAC_VER_2 ? "2.0" : "1.0";
}
static inline const char *uac_version_source_name(int f)
{
    return f == UAC_FROM_PROTOCOL ? "protocol" : f == UAC_FROM_HEADER ? "header" : "descriptor";
}

/* A Feature Unit control on the playback path. The device is often left muted
 * or at minimum gain after enumeration, so the driver sets every one of these
 * to unmuted and 0 dB (clamped to the range the unit reports). `channel` is the
 * channel number in the request: 0 is the unit's master control, 1.. its
 * individual channels. */
typedef struct {
    int unit;               /* feature unit ID */
    int channel;            /* 0: master, 1..: one channel */
    bool mute;              /* the host may write the mute control */
    bool volume;            /* the host may write the volume control */
} uac_fu_t;

/* The USB Audio class version of a configuration (UAC_VER_*; 0 when it has no
 * audio interface). A streaming interface's bInterfaceProtocol decides it as in
 * Linux (0x00 class 1, 0x20 class 2, 0x30 class 3); the control header and the
 * descriptor shapes correct a device that reports the wrong one. */
int uac_version(const uint8_t *cfg, int len);

/* true when the configuration has an audio control interface and a streaming
 * alternate setting with an isochronous OUT endpoint and a known format */
bool uac_parse(const uint8_t *cfg, int len, uac_fmt_t *o);

/* the same, choosing among the alternate settings the one nearest to `rate` Hz
 * and `bits`-bit samples (stereo first, then the sample size, then the rate);
 * a class 1 stream's rate is the listed one nearest to `rate`. uac_parse is
 * this with 48000 and 16. */
bool uac_parse_format(const uint8_t *cfg, int len, int rate, int bits, uac_fmt_t *o);

/* the feature units on the playback path, at most max; returns how many */
int uac_feature_units(const uint8_t *cfg, int len, int link, bool class2,
                      uac_fu_t *out, int max);

#endif
