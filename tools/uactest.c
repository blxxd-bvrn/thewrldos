/* Host-side checks for the USB audio descriptor parser (used by
 * make check-audio). A class 1 device lists its rates in the format
 * descriptor; a class 2 one leaves the rate to its clock source entity. */
#include "uac.h"
#include <stdio.h>
#include <string.h>

static int fails, checks;
static void check(const char *what, long got, long want)
{
    checks++;
    if (got != want) { printf("FAIL %s: got %ld, wanted %ld\n", what, got, want); fails++; }
}

/* A class 1 configuration: control interface 0, streaming interface 1 with an
 * empty alternate setting 0 and a 48 kHz stereo 16-bit alternate setting 1. */
static const unsigned char uac1[] = {
    9, 2, 0x4A, 0, 2, 1, 0, 0x80, 50,

    9, 4, 0, 0, 0, 1, 1, 0, 0,                       /* interface 0: audio control */
    9, 0x24, 1, 0x00, 0x01, 0x1C, 0x00, 1, 1,        /* AC header, bcdADC 1.00 */

    9, 4, 1, 0, 0, 1, 2, 0, 0,                       /* interface 1 alt 0: streaming */
    7, 0x24, 1, 1, 0, 0x01, 0x00,                     /* AS header, terminal 1 */

    9, 4, 1, 1, 1, 1, 2, 0, 0,                       /* interface 1 alt 1: one endpoint */
    7, 0x24, 1, 1, 0, 0x01, 0x00,
    11, 0x24, 2, 1, 2, 2, 16, 1, 0x80, 0xBB, 0x00,   /* format 1: 2 ch, 2 B, 16 bit, 48 kHz */
    9, 5, 0x01, 1, 0xC0, 0x00, 1, 0, 0               /* ISO OUT, 192 bytes, every frame */
};

/* A class 2 configuration: the format has no rate list; the output terminal 4
 * is fed by clock source 41, and the stream is linked to terminal 4. */
static const unsigned char uac2[] = {
    9, 2, 0x46, 0, 2, 1, 0, 0x80, 50,

    9, 4, 0, 0, 0, 1, 1, 0, 0,
    9, 0x24, 1, 0x00, 0x02, 1, 0x1C, 0x00, 0,
    8, 0x24, 10, 41, 3, 3, 0, 0,                     /* clock source 41, programmable */
    12, 0x24, 3, 4, 0x01, 0x03, 0, 5, 41, 0, 0, 0,   /* output terminal 4, clock 41 */

    9, 4, 1, 0, 0, 1, 2, 0x20, 0,
    16, 0x24, 1, 4, 0, 1, 1, 0, 0, 0, 2, 3, 0, 0, 0, 0,   /* AS header, terminal 4 */

    9, 4, 1, 1, 1, 1, 2, 0x20, 0,
    16, 0x24, 1, 4, 0, 1, 1, 0, 0, 0, 2, 3, 0, 0, 0, 0,
    6, 0x24, 2, 1, 2, 16,                            /* format 1: 2 ch, 2 B, 16 bit (class 2) */
    9, 5, 0x01, 1, 0x18, 0x00, 1, 0, 0               /* ISO OUT, 24 bytes per microframe */
};

/* Feature units: input terminal 1 -> feature unit 2 -> speaker 3. The class 1
 * master control is mute+volume, so exactly one control is programmable. */
static const unsigned char uac1fu[] = {
    9, 4, 0, 0, 0, 1, 1, 0, 0,
    9, 0x24, 1, 0x00, 0x01, 0x22, 0x00, 1, 1,
    12, 0x24, 2, 1, 0x01, 0x01, 0, 2, 0x03, 0x00, 0, 0,
    13, 0x24, 6, 2, 1, 2, 0x03, 0x00, 0x00, 0x00, 0x00, 0x00, 0,
    9, 0x24, 3, 3, 0x01, 0x03, 0, 2, 0
};
/* The class 2 feature unit has 4-byte control bitmaps: mute bits 0-1 and
 * volume bits 2-3, both host-programmable in the master control. */
static const unsigned char uac2fu[] = {
    9, 4, 0, 0, 0, 1, 1, 0, 0,
    9, 0x24, 1, 0x00, 0x02, 1, 0x22, 0x00, 0,
    17, 0x24, 2, 1, 0x01, 0x01, 0, 41, 2, 0x03, 0x00, 0x00, 0x00, 0, 0x00, 0x00, 0,
    18, 0x24, 6, 2, 1, 0x0F, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0,
    12, 0x24, 3, 3, 0x01, 0x03, 0, 2, 41, 0x00, 0x00, 0
};
/* The class 1 master control is absent; channels 1 and 2 each have mute+volume. */
static const unsigned char uac1ch[] = {
    9, 4, 0, 0, 0, 1, 1, 0, 0,
    9, 0x24, 1, 0x00, 0x01, 0x22, 0x00, 1, 1,
    12, 0x24, 2, 1, 0x01, 0x01, 0, 2, 0x03, 0x00, 0, 0,
    13, 0x24, 6, 2, 1, 2, 0x00, 0x00, 0x03, 0x00, 0x03, 0x00, 0,
    9, 0x24, 3, 3, 0x01, 0x03, 0, 2, 0
};

int main(void)
{
    uac_fmt_t f;

    check("uac1 parse", uac_parse(uac1, sizeof uac1, &f), 1);
    check("uac1 control interface", f.ac, 0);
    check("uac1 stream interface", f.stream, 1);
    check("uac1 alternate setting", f.alt, 1);
    check("uac1 endpoint", f.ep, 1);
    check("uac1 max packet", f.maxpkt, 192);
    check("uac1 interval", f.interval, 1);
    check("uac1 rate", f.rate, 48000);
    check("uac1 channels", f.channels, 2);
    check("uac1 frame bytes", f.frame_bytes, 2);
    check("uac1 is class 1", f.class2, 0);
    check("uac1 version", f.version, UAC_VER_1);
    check("uac1 version from protocol", f.vfrom, UAC_FROM_PROTOCOL);
    check("uac1 detector", uac_version(uac1, sizeof uac1), UAC_VER_1);

    check("uac2 parse", uac_parse(uac2, sizeof uac2, &f), 1);
    check("uac2 control interface", f.ac, 0);
    check("uac2 stream interface", f.stream, 1);
    check("uac2 alternate setting", f.alt, 1);
    check("uac2 endpoint", f.ep, 1);
    check("uac2 max packet", f.maxpkt, 24);
    check("uac2 interval", f.interval, 1);
    check("uac2 rate comes from the clock", f.rate, 0);
    check("uac2 is class 2", f.class2, 1);
    check("uac2 clock source", f.clock, 41);
    check("uac2 terminal link", f.link, 4);
    check("uac2 channels", f.channels, 2);
    check("uac2 frame bytes", f.frame_bytes, 2);
    check("uac2 bits", f.bits, 16);
    check("uac2 format was read", f.assumed, 0);
    check("uac2 is signed PCM", f.pcm8, 0);
    check("uac2 version", f.version, UAC_VER_2);
    check("uac2 version from protocol", f.vfrom, UAC_FROM_PROTOCOL);
    check("uac2 detector", uac_version(uac2, sizeof uac2), UAC_VER_2);

    {   /* class 2, 24-bit samples in 4-byte subslots, and an endpoint whose
         * wMaxPacketSize carries a multiplier in bits 12:11 (masked off) */
        static const unsigned char uac2_24[] = {
            9, 2, 0x4A, 0, 1, 1, 0, 0x80, 50,
            9, 4, 0, 0, 0, 1, 1, 0, 0,
            9, 0x24, 1, 0x00, 0x02, 2, 0x1C, 0x00, 0,
            8, 0x24, 10, 41, 3, 3, 0, 0,
            12, 0x24, 3, 4, 0x01, 0x03, 0, 5, 41, 0, 0, 0,
            9, 4, 1, 1, 1, 1, 2, 0x20, 0,
            16, 0x24, 1, 4, 0, 1, 1, 0, 0, 0, 2, 3, 0, 0, 0, 0,
            6, 0x24, 2, 1, 4, 24,
            9, 5, 0x01, 1, 0xC0, 0x09, 1, 0, 0
        };
        check("uac2 24-bit parses", uac_parse(uac2_24, sizeof uac2_24, &f), 1);
        check("uac2 24-bit channels", f.channels, 2);
        check("uac2 24-bit subslot", f.frame_bytes, 4);
        check("uac2 24-bit resolution", f.bits, 24);
        check("uac2 packet size is masked", f.maxpkt, 0x1C0);
        check("uac2 24-bit clock", f.clock, 41);
    }

    {   /* class 2 firmware that leaves bInterfaceProtocol at 0x00: the control
         * header (bcdADC 2.00) and the class 2 descriptor shapes correct it */
        static const unsigned char badproto[] = {
            9, 4, 0, 0, 0, 1, 1, 0, 0,
            9, 0x24, 1, 0x00, 0x02, 1, 0x1C, 0x00, 0,
            8, 0x24, 10, 41, 3, 3, 0, 0,
            12, 0x24, 3, 4, 0x01, 0x03, 0, 5, 41, 0, 0, 0,
            9, 4, 1, 1, 1, 1, 2, 0, 0,
            16, 0x24, 1, 4, 0, 1, 1, 0, 0, 0, 2, 3, 0, 0, 0, 0,
            6, 0x24, 2, 1, 2, 16,
            7, 5, 0x01, 5, 0x60, 0x00, 1
        };
        check("bad protocol parses", uac_parse(badproto, sizeof badproto, &f), 1);
        check("bad protocol is class 2", f.class2, 1);
        check("bad protocol version", f.version, UAC_VER_2);
        check("bad protocol version from header", f.vfrom, UAC_FROM_HEADER);
        check("bad protocol channels", f.channels, 2);
        check("bad protocol clock", f.clock, 41);
    }
    {   /* an unknown protocol: the header decides, then the descriptor shape */
        static const unsigned char unknown[] = {
            9, 4, 0, 0, 0, 1, 1, 0, 0,
            9, 0x24, 1, 0x00, 0x02, 1, 0x1C, 0x00, 0,
            8, 0x24, 10, 41, 3, 3, 0, 0,
            12, 0x24, 3, 4, 0x01, 0x03, 0, 5, 41, 0, 0, 0,
            9, 4, 1, 1, 1, 1, 2, 0x55, 0,
            16, 0x24, 1, 4, 0, 1, 1, 0, 0, 0, 2, 3, 0, 0, 0, 0,
            6, 0x24, 2, 1, 2, 16,
            7, 5, 0x01, 5, 0x60, 0x00, 1
        };
        check("unknown protocol version", uac_version(unknown, sizeof unknown), UAC_VER_2);
        check("unknown protocol parses", uac_parse(unknown, sizeof unknown, &f), 1);
        check("unknown protocol from header", f.vfrom, UAC_FROM_HEADER);
        static const unsigned char shape[] = {
            9, 4, 0, 0, 0, 1, 1, 0, 0,
            9, 0x24, 1, 0x00, 0x00, 1, 0x1C, 0x00, 0,
            9, 4, 1, 1, 1, 1, 2, 0x55, 0,
            16, 0x24, 1, 1, 0, 1, 1, 0, 0, 0, 2, 3, 0, 0, 0, 0,
            6, 0x24, 2, 1, 2, 16,
            7, 5, 0x01, 5, 0x60, 0x00, 1
        };
        check("shape version", uac_version(shape, sizeof shape), UAC_VER_2);
        check("shape parses", uac_parse(shape, sizeof shape, &f), 1);
        check("shape version from descriptors", f.vfrom, UAC_FROM_SHAPE);
    }
    {   /* class 2 with an eight-byte (padded) format descriptor and protocol 0x00:
         * the 16-byte AS_GENERAL still proves the class, and Linux accepts a
         * class 2 format descriptor of six bytes or more */
        static const unsigned char padded[] = {
            9, 4, 0, 0, 0, 1, 1, 0, 0,
            9, 0x24, 1, 0x00, 0x02, 1, 0x1C, 0x00, 0,
            8, 0x24, 10, 41, 3, 3, 0, 0,
            12, 0x24, 3, 4, 0x01, 0x03, 0, 5, 41, 0, 0, 0,
            9, 4, 1, 1, 1, 1, 2, 0, 0,
            16, 0x24, 1, 4, 0, 1, 1, 0, 0, 0, 2, 3, 0, 0, 0, 0,
            8, 0x24, 2, 1, 2, 16, 0, 0,
            7, 5, 0x01, 5, 0x60, 0x00, 1
        };
        check("padded class 2 parses", uac_parse(padded, sizeof padded, &f), 1);
        check("padded class 2 version", f.version, UAC_VER_2);
        check("padded class 2 channels", f.channels, 2);
        check("padded class 2 bits", f.bits, 16);
        check("padded class 2 clock", f.clock, 41);
    }
    {   /* a streaming interface with no AudioControl interface is still listed */
        static const unsigned char noac[] = {
            9, 4, 1, 1, 1, 1, 2, 0x20, 0,
            16, 0x24, 1, 1, 0, 1, 1, 0, 0, 0, 2, 3, 0, 0, 0, 0,
            6, 0x24, 2, 1, 2, 16,
            7, 5, 0x01, 5, 0x60, 0x00, 1
        };
        check("stream without control interface parses", uac_parse(noac, sizeof noac, &f), 1);
        check("stream without control interface number", f.ac, f.stream);
        check("stream without control interface class", f.version, UAC_VER_2);
    }
    {   /* a device exposing both classes: the class 2 stream is chosen even though
         * the 16-bit class 1 stream fits the asked format more closely */
        static const unsigned char both[] = {
            9, 4, 0, 0, 0, 1, 1, 0, 0,
            9, 0x24, 1, 0x00, 0x02, 1, 0x1C, 0x00, 0,
            8, 0x24, 10, 41, 3, 3, 0, 0,
            12, 0x24, 3, 4, 0x01, 0x03, 0, 5, 41, 0, 0, 0,
            9, 4, 1, 1, 1, 1, 2, 0, 0,
            7, 0x24, 1, 1, 0, 0x01, 0x00,
            11, 0x24, 2, 1, 2, 2, 16, 1, 0x80, 0xBB, 0x00,
            9, 5, 0x01, 1, 0xC0, 0x00, 1, 0, 0,
            9, 4, 2, 1, 1, 1, 2, 0x20, 0,
            16, 0x24, 1, 1, 0, 1, 1, 0, 0, 0, 2, 3, 0, 0, 0, 0,
            6, 0x24, 2, 1, 3, 24,
            7, 5, 0x01, 5, 0x60, 0x00, 1
        };
        check("both classes parses", uac_parse(both, sizeof both, &f), 1);
        check("both classes prefers class 2", f.version, UAC_VER_2);
        check("both classes stream", f.stream, 2);
        check("both classes bits", f.bits, 24);
    }
    {   /* the class 2 stream advertises only IEEE float: the class 1 PCM stream wins */
        static const unsigned char nonpcm[] = {
            9, 4, 0, 0, 0, 1, 1, 0, 0,
            9, 0x24, 1, 0x00, 0x02, 1, 0x1C, 0x00, 0,
            8, 0x24, 10, 41, 3, 3, 0, 0,
            12, 0x24, 3, 4, 0x01, 0x03, 0, 5, 41, 0, 0, 0,
            9, 4, 1, 1, 1, 1, 2, 0, 0,
            7, 0x24, 1, 1, 0, 0x01, 0x00,
            11, 0x24, 2, 1, 2, 2, 16, 1, 0x80, 0xBB, 0x00,
            9, 5, 0x01, 1, 0xC0, 0x00, 1, 0, 0,
            9, 4, 2, 1, 1, 1, 2, 0x20, 0,
            16, 0x24, 1, 1, 0, 1, 4, 0, 0, 0, 2, 3, 0, 0, 0, 0,
            6, 0x24, 2, 1, 3, 24,
            7, 5, 0x01, 5, 0x60, 0x00, 1
        };
        check("non-PCM class 2 parses", uac_parse(nonpcm, sizeof nonpcm, &f), 1);
        check("non-PCM class 2 keeps class 1", f.version, UAC_VER_1);
        check("non-PCM class 2 stream", f.stream, 1);
        check("non-PCM class 2 bits", f.bits, 16);
    }
    {   /* protocol 0x00 and a class 1-sized AS_GENERAL, but a six-byte format
         * type I, which class 1 never is: the stream is read as class 2 */
        static const unsigned char rescue[] = {
            9, 4, 0, 0, 0, 1, 1, 0, 0,
            9, 0x24, 1, 0x00, 0x02, 1, 0x1C, 0x00, 0,
            8, 0x24, 10, 41, 3, 3, 0, 0,
            17, 0x24, 2, 1, 0x01, 0x01, 0, 41, 2, 3, 0, 0, 0, 0, 0, 0, 0,
            9, 4, 1, 1, 1, 1, 2, 0, 0,
            7, 0x24, 1, 1, 0, 1, 1,
            6, 0x24, 2, 1, 2, 16,
            7, 5, 0x01, 5, 0x60, 0x00, 1
        };
        check("six-byte format is class 2", uac_parse(rescue, sizeof rescue, &f), 1);
        check("six-byte format version", f.version, UAC_VER_2);
        check("six-byte format channels", f.channels, 2);
        check("six-byte format clock", f.clock, 41);
    }
    {   /* protocol 0x20 but a class 1 format descriptor with a rate list: the
         * class 2 reading would take the channel count for a subslot size */
        static const unsigned char badfmt[] = {
            9, 4, 0, 0, 0, 1, 1, 0x20, 0,
            9, 0x24, 1, 0x00, 0x02, 1, 0x1C, 0x00, 0,
            8, 0x24, 10, 41, 3, 3, 0, 0,
            9, 4, 1, 1, 1, 1, 2, 0x20, 0,
            16, 0x24, 1, 4, 0, 1, 1, 0, 0, 0, 6, 0x3F, 0, 0, 0, 0,
            11, 0x24, 2, 1, 6, 2, 16, 1, 0x80, 0xBB, 0x00,
            9, 5, 0x01, 5, 0xC0, 0x00, 1, 0, 0
        };
        check("class 1 format on class 2 protocol parses", uac_parse(badfmt, sizeof badfmt, &f), 1);
        check("class 1 format on class 2 protocol version", f.version, UAC_VER_1);
        check("class 1 format on class 2 protocol channels", f.channels, 6);
        check("class 1 format on class 2 protocol rate", f.rate, 48000);
    }
    {   /* class 3 is detected and parsed, so the caller can report it */
        static const unsigned char uac3[] = {
            9, 4, 0, 0, 0, 1, 1, 0, 0,
            9, 0x24, 1, 0x00, 0x03, 1, 0x1C, 0x00, 0,
            9, 4, 1, 1, 1, 1, 2, 0x30, 0,
            16, 0x24, 1, 1, 0, 1, 1, 0, 0, 0, 2, 3, 0, 0, 0, 0,
            6, 0x24, 2, 1, 2, 16,
            7, 5, 0x01, 5, 0x60, 0x00, 1
        };
        check("uac3 detector", uac_version(uac3, sizeof uac3), UAC_VER_3);
        check("uac3 parses", uac_parse(uac3, sizeof uac3, &f), 1);
        check("uac3 version", f.version, UAC_VER_3);
        check("uac3 is class 2 shaped", f.class2, 1);
    }
    {   /* Linux takes a class 1 channel count from the linked input terminal */
        static const unsigned char term[] = {
            9, 4, 0, 0, 0, 1, 1, 0, 0,
            9, 0x24, 1, 0x00, 0x01, 0x14, 0x00, 1, 1,
            12, 0x24, 2, 1, 0x01, 0x01, 0, 6, 0x3F, 0x00, 0, 0,
            9, 4, 1, 1, 1, 1, 2, 0, 0,
            7, 0x24, 1, 1, 0, 0x01, 0x00,
            11, 0x24, 2, 1, 2, 2, 16, 1, 0x80, 0xBB, 0x00,
            9, 5, 0x01, 1, 0xC0, 0x00, 1, 0, 0
        };
        check("terminal channels parse", uac_parse(term, sizeof term, &f), 1);
        check("terminal channels", f.channels, 6);
        check("terminal version", f.version, UAC_VER_1);
    }
    {   /* a truncated class 1 format descriptor (length 7) is not trusted:
         * the stream is listed with the assumed stereo format instead */
        static const unsigned char shortfmt[] = {
            9, 4, 0, 0, 0, 1, 1, 0, 0,
            9, 0x24, 1, 0x00, 0x01, 0x14, 0x00, 1, 1,
            9, 4, 1, 1, 1, 1, 2, 0, 0,
            7, 0x24, 1, 1, 0, 0x01, 0x00,
            7, 0x24, 2, 1, 2, 2, 16,
            9, 5, 0x01, 1, 0xC0, 0x00, 1, 0, 0
        };
        check("short format still parses", uac_parse(shortfmt, sizeof shortfmt, &f), 1);
        check("short format is assumed", f.assumed, 1);
        check("short format is class 1", f.class2, 0);
        check("short format rate", f.rate, 48000);
        check("short format channels", f.channels, 2);
    }
    {   /* a configuration with no audio interface at all */
        static const unsigned char none[] = { 9, 2, 9, 0, 1, 1, 0, 0x80, 50,
                                              9, 4, 0, 0, 0, 3, 1, 1, 0 };
        check("no audio is refused", uac_parse(none, sizeof none, &f), 0);
        check("no audio version", uac_version(none, sizeof none), UAC_VER_NONE);
    }
    {   /* a streaming interface whose format is not 16-bit stereo is still read */
        static const unsigned char mono[] = {
            9, 2, 0x36, 0, 2, 1, 0, 0x80, 50,
            9, 4, 0, 0, 0, 1, 1, 0, 0,
            9, 0x24, 1, 0x00, 0x01, 0x14, 0x00, 1, 1,
            9, 4, 1, 1, 1, 1, 2, 0, 0,
            7, 0x24, 1, 1, 0, 0x01, 0x00,
            11, 0x24, 2, 1, 1, 2, 16, 1, 0x80, 0xBB, 0x00,
            9, 5, 0x01, 1, 0x60, 0x00, 1, 0, 0
        };
        check("mono parses", uac_parse(mono, sizeof mono, &f), 1);
        check("mono channels", f.channels, 1);
    }
    {   /* a stream with no format descriptor we read: assume 48 kHz stereo 16-bit */
        static const unsigned char nofmt[] = {
            9, 2, 0x36, 0, 2, 1, 0, 0x80, 50,
            9, 4, 0, 0, 0, 1, 1, 0, 0,
            9, 0x24, 1, 0x00, 0x01, 0x14, 0x00, 1, 1,
            9, 4, 1, 1, 1, 1, 2, 0, 0,
            7, 0x24, 1, 1, 0, 0x01, 0x00,
            9, 5, 0x01, 1, 0xC0, 0x00, 1, 0, 0
        };
        check("no format still parses", uac_parse(nofmt, sizeof nofmt, &f), 1);
        check("no format is assumed", f.assumed, 1);
        check("no format channels", f.channels, 2);
        check("no format is class 1", f.class2, 0);
        check("no format rate", f.rate, 48000);
        check("no format version", f.version, UAC_VER_1);
    }

    {   /* the feature units on the playback path, for both classes */
        uac_fu_t fu[16];
        int n = uac_feature_units(uac1fu, sizeof uac1fu, 1, false, fu, 16);
        check("uac1 feature count", n, 1);
        check("uac1 feature unit", fu[0].unit, 2);
        check("uac1 feature channel", fu[0].channel, 0);
        check("uac1 feature mute", fu[0].mute, 1);
        check("uac1 feature volume", fu[0].volume, 1);

        n = uac_feature_units(uac2fu, sizeof uac2fu, 1, true, fu, 16);
        check("uac2 feature count", n, 1);
        check("uac2 feature unit", fu[0].unit, 2);
        check("uac2 feature channel", fu[0].channel, 0);
        check("uac2 feature mute", fu[0].mute, 1);
        check("uac2 feature volume", fu[0].volume, 1);

        n = uac_feature_units(uac1ch, sizeof uac1ch, 1, false, fu, 16);
        check("channel controls count", n, 2);
        check("channel 1", fu[0].channel, 1);
        check("channel 2", fu[1].channel, 2);

        n = uac_feature_units(uac1fu, sizeof uac1fu, 1, false, fu, 1);
        check("feature max is respected", n, 1);
    }

    {   /* the default format picks the alternate setting: 16-bit at 44.1/48 kHz,
         * or 24-bit (3-byte subframes) at 48/96 kHz */
        static const unsigned char multi[] = {
            9, 4, 0, 0, 0, 1, 1, 0, 0,
            9, 0x24, 1, 0x00, 0x01, 0x14, 0x00, 1, 1,
            9, 4, 1, 0, 0, 1, 2, 0, 0,
            9, 4, 1, 1, 1, 1, 2, 0, 0,
            7, 0x24, 1, 1, 0, 0x01, 0x00,
            14, 0x24, 2, 1, 2, 2, 16, 2, 0x44, 0xAC, 0x00, 0x80, 0xBB, 0x00,
            9, 5, 0x01, 1, 0xC4, 0x00, 1, 0, 0,
            9, 4, 1, 2, 1, 1, 2, 0, 0,
            7, 0x24, 1, 1, 0, 0x01, 0x00,
            14, 0x24, 2, 1, 2, 3, 24, 2, 0x80, 0xBB, 0x00, 0x00, 0x77, 0x01,
            9, 5, 0x01, 1, 0x40, 0x02, 1, 0, 0
        };
        check("48k 16-bit parses", uac_parse_format(multi, sizeof multi, 48000, 16, &f), 1);
        check("48k 16-bit alternate setting", f.alt, 1);
        check("48k 16-bit rate", f.rate, 48000);
        check("48k 16-bit sample size", f.frame_bytes, 2);
        uac_parse_format(multi, sizeof multi, 96000, 24, &f);
        check("96k 24-bit alternate setting", f.alt, 2);
        check("96k 24-bit rate", f.rate, 96000);
        check("96k 24-bit sample size", f.frame_bytes, 3);
        check("96k 24-bit resolution", f.bits, 24);
        uac_parse_format(multi, sizeof multi, 44100, 16, &f);
        check("44.1k rate", f.rate, 44100);
        uac_parse_format(multi, sizeof multi, 8000, 8, &f);
        check("8k 8-bit falls back to 16-bit", f.frame_bytes, 2);
        check("8k 8-bit nearest rate", f.rate, 44100);
        uac_parse(multi, sizeof multi, &f);
        check("plain parse is 48k 16-bit", f.alt, 1);
    }

    {   /* names shown in the Sound page and Device Manager */
        check("version name 2.0", strcmp(uac_version_name(UAC_VER_2), "2.0") == 0, 1);
        check("version name 1.0", strcmp(uac_version_name(UAC_VER_1), "1.0") == 0, 1);
        check("version name 3.0", strcmp(uac_version_name(UAC_VER_3), "3.0") == 0, 1);
        check("source name protocol", strcmp(uac_version_source_name(UAC_FROM_PROTOCOL), "protocol") == 0, 1);
        check("source name header", strcmp(uac_version_source_name(UAC_FROM_HEADER), "header") == 0, 1);
        check("source name descriptor", strcmp(uac_version_source_name(UAC_FROM_SHAPE), "descriptor") == 0, 1);
    }

    {   /* class 2 clock selector: current input and both resolved sources */
        static const unsigned char sel[] = {
            9, 4, 0, 0, 0, 1, 1, 0x20, 0,
            9, 0x24, 1, 0, 2, 1, 0x30, 0, 0,
            8, 0x24, 10, 41, 3, 3, 0, 0,
            8, 0x24, 10, 42, 3, 3, 0, 0,
            8, 0x24, 11, 40, 2, 41, 42, 0,
            17, 0x24, 2, 1, 0x01, 0x01, 0, 40, 2, 3, 0, 0, 0, 0, 0, 0, 0,
            12, 0x24, 3, 3, 0x01, 0x03, 0, 1, 40, 0, 0, 0,
            9, 4, 1, 1, 1, 1, 2, 0x20, 0,
            16, 0x24, 1, 1, 0, 1, 1, 0, 0, 0, 2, 3, 0, 0, 0, 0,
            6, 0x24, 2, 1, 2, 16,
            7, 5, 0x01, 5, 0x60, 0x00, 1
        };
        check("clock selector parses", uac_parse(sel, sizeof sel, &f), 1);
        check("clock selector id", f.clock_sel, 40);
        check("clock selector pin count", f.clock_npins, 2);
        check("clock selector source 1", f.clock_src[0], 41);
        check("clock selector source 2", f.clock_src[1], 42);
        check("clock selector default source", f.clock, 41);
    }

    {   /* 32-bit container with bBitResolution omitted, and 20-bit in 3 bytes */
        static const unsigned char b32[] = {
            9, 4, 0, 0, 0, 1, 1, 0x20, 0,
            9, 0x24, 1, 0, 2, 1, 0x1C, 0, 0,
            8, 0x24, 10, 41, 3, 3, 0, 0,
            12, 0x24, 3, 4, 0x01, 0x03, 0, 5, 41, 0, 0, 0,
            9, 4, 1, 1, 1, 1, 2, 0x20, 0,
            16, 0x24, 1, 4, 0, 1, 1, 0, 0, 0, 2, 3, 0, 0, 0, 0,
            6, 0x24, 2, 1, 4, 0,
            7, 5, 0x01, 5, 0xC0, 0x00, 1
        };
        check("32-bit with zero resolution parses", uac_parse(b32, sizeof b32, &f), 1);
        check("32-bit frame bytes", f.frame_bytes, 4);
        check("32-bit resolution filled from subslot", f.bits, 32);
        static const unsigned char b20[] = {
            9, 4, 0, 0, 0, 1, 1, 0x20, 0,
            9, 0x24, 1, 0, 2, 1, 0x1C, 0, 0,
            8, 0x24, 10, 41, 3, 3, 0, 0,
            12, 0x24, 3, 4, 0x01, 0x03, 0, 5, 41, 0, 0, 0,
            9, 4, 1, 1, 1, 1, 2, 0x20, 0,
            16, 0x24, 1, 4, 0, 1, 1, 0, 0, 0, 2, 3, 0, 0, 0, 0,
            6, 0x24, 2, 1, 3, 20,
            7, 5, 0x01, 5, 0x60, 0x00, 1
        };
        check("20-bit in 3-byte subslot parses", uac_parse(b20, sizeof b20, &f), 1);
        check("20-bit resolution", f.bits, 20);
    }

    {   /* non-PCM class 2 only, non-PCM class 1, and bad format type are rejected */
        static const unsigned char flt2[] = {
            9, 4, 0, 0, 0, 1, 1, 0x20, 0,
            9, 0x24, 1, 0, 2, 1, 0x1C, 0, 0,
            8, 0x24, 10, 41, 3, 3, 0, 0,
            12, 0x24, 3, 4, 0x01, 0x03, 0, 5, 41, 0, 0, 0,
            9, 4, 1, 1, 1, 1, 2, 0x20, 0,
            16, 0x24, 1, 4, 0, 1, 4, 0, 0, 0, 2, 3, 0, 0, 0, 0,
            6, 0x24, 2, 1, 2, 16,
            7, 5, 0x01, 5, 0x60, 0x00, 1
        };
        check("only-float class 2 rejected", uac_parse(flt2, sizeof flt2, &f), 0);
        static const unsigned char flt1[] = {
            9, 4, 0, 0, 0, 1, 1, 0, 0,
            9, 0x24, 1, 0x00, 0x01, 0x1C, 0x00, 1, 1,
            9, 4, 1, 1, 1, 1, 2, 0, 0,
            7, 0x24, 1, 1, 0, 0x03, 0x00,
            11, 0x24, 2, 1, 2, 2, 16, 1, 0x80, 0xBB, 0x00,
            9, 5, 0x01, 1, 0xC0, 0x00, 1, 0, 0
        };
        check("float class 1 rejected", uac_parse(flt1, sizeof flt1, &f), 0);
        static const unsigned char ft2[] = {
            9, 4, 0, 0, 0, 1, 1, 0x20, 0,
            9, 0x24, 1, 0, 2, 1, 0x1C, 0, 0,
            8, 0x24, 10, 41, 3, 3, 0, 0,
            12, 0x24, 3, 4, 0x01, 0x03, 0, 5, 41, 0, 0, 0,
            9, 4, 1, 1, 1, 1, 2, 0x20, 0,
            16, 0x24, 1, 4, 0, 2, 1, 0, 0, 0, 2, 3, 0, 0, 0, 0,
            6, 0x24, 2, 1, 2, 16,
            7, 5, 0x01, 5, 0x60, 0x00, 1
        };
        check("format type II rejected", uac_parse(ft2, sizeof ft2, &f), 0);
    }

    {   /* non-audio configurations must never be classified as USB audio */
        static const unsigned char hid[] = {
            9, 2, 0x22, 0, 1, 1, 0, 0x80, 50,
            9, 4, 0, 0, 1, 3, 1, 1, 0,                    /* interface 0: HID */
            9, 0x21, 0x11, 0x01, 0, 1, 0x22, 0x3F, 0
        };
        check("HID config is not audio", uac_version(hid, sizeof hid), UAC_VER_NONE);
        check("HID config has no playback", uac_parse(hid, sizeof hid, &f), 0);
        static const unsigned char audio_no_stream[] = {
            9, 2, 0x22, 0, 1, 1, 0, 0x80, 50,
            9, 4, 0, 0, 0, 1, 1, 0, 0,                    /* audio control only */
            9, 0x24, 1, 0x00, 0x01, 0x1C, 0x00, 1, 1
        };
        check("control-only audio detected as class 1", uac_version(audio_no_stream, sizeof audio_no_stream), UAC_VER_1);
        check("control-only audio has no playback", uac_parse(audio_no_stream, sizeof audio_no_stream, &f), 0);
    }

    {   /* AS descriptor before AC: the stream must still name the real AC interface */
        static const unsigned char as_first[] = {
            9, 4, 1, 1, 1, 1, 2, 0x20, 0,
            16, 0x24, 1, 4, 0, 1, 1, 0, 0, 0, 2, 3, 0, 0, 0, 0,
            6, 0x24, 2, 1, 2, 16,
            7, 5, 0x01, 5, 0x60, 0x00, 1,
            9, 4, 0, 0, 0, 1, 1, 0, 0,
            9, 0x24, 1, 0, 2, 1, 0x1C, 0, 0,
            8, 0x24, 10, 41, 3, 3, 0, 0,
            12, 0x24, 3, 4, 0x01, 0x03, 0, 5, 41, 0, 0, 0
        };
        check("AS before AC parses", uac_parse(as_first, sizeof as_first, &f), 1);
        check("AS before AC gets real AC interface", f.ac, 0);
        check("AS before AC clock", f.clock, 41);
    }

    if (fails) { printf("%d check(s) failed\n", fails); return 1; }
    printf("all %d checks passed\n", checks);
    return 0;
}
