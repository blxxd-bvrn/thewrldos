/* Host checks for the pure HDA routing helpers and verb encodings used by the
 * kernel HDA driver (no hardware or I/O). */
#include "types.h"
#include "hda_verbs.h"
#include "hda_route.h"
#include <stdio.h>
#include <string.h>

static int checks, fails;
static void check(const char *what, long got, long want)
{
    checks++;
    if (got != want) { printf("FAIL %s: got %ld, wanted %ld\n", what, got, want); fails++; }
}

int main(void)
{
    uint16_t out[32];
    int n;

    {   /* connection-list expansion: normal entries, short and long ranges */
        static const uint16_t shortmix[] = { 2, 0x84, 0x06, 7 };
        n = hda_connlist_expand(shortmix, (int)ARRAY_LEN(shortmix), false, out, 32);
        check("short range count", n, 5);
        check("short range first", out[0], 2);
        check("short range expanded first", out[1], 4);
        check("short range expanded last", out[3], 6);
        check("short range tail", out[4], 7);
        check("short range extra", out[5], 0);
        static const uint16_t longmix[] = { 0x8003, 0x0005, 9 };
        n = hda_connlist_expand(longmix, (int)ARRAY_LEN(longmix), true, out, 32);
        check("long range count", n, 4);
        check("long range expanded", out[0] == 3 && out[1] == 4 && out[2] == 5 && out[3] == 9, 1);
        static const uint16_t rev[] = { 0x85, 0x02 };
        n = hda_connlist_expand(rev, 2, false, out, 32);
        check("reversed range normalised", n == 4 && out[0] == 2 && out[3] == 5, 1);
        static const uint16_t dangling[] = { 0x82 };
        n = hda_connlist_expand(dangling, 1, false, out, 32);
        check("dangling range ignored", n, 0);
        static const uint16_t many[] = { 1, 2, 3, 4, 5 };
        n = hda_connlist_expand(many, 5, false, out, 3);
        check("connection output bounded", n, 3);
    }

    {   /* config-default decoding */
        uint32_t cfg = (1u << 24) | (2u << 20) | (3u << 16) | (1u << 12) | (1u << 8);
        check("cfg valid", hda_cfg_valid(cfg), 1);
        check("cfg zero invalid", hda_cfg_valid(0), 0);
        check("cfg all-ones invalid", hda_cfg_valid(0xFFFFFFFFu), 0);
        check("cfg devtype", hda_cfg_devtype(cfg), 2);
        check("cfg connectivity", hda_cfg_connectivity(cfg), 0);
        check("cfg no-presence", hda_cfg_no_presence(cfg), 1);
        check("cfg no-presence clear", hda_cfg_no_presence(0), 0);
    }

    {   /* pin capability/presence rules */
        uint32_t pc = (1u << 4) | (1u << 2) | (1u << 1);
        check("pin output capable", hda_pin_is_output(pc), 1);
        check("pin not output", hda_pin_is_output(0), 0);
        check("pin digital by HDMI pin cap", hda_pin_is_digital(pc | (1u << 7), 0, 0), 1);
        check("pin digital by widget cap", hda_pin_is_digital(pc, HDA_WCAP_DIGITAL, 0), 1);
        check("pin vref bit is not digital", hda_pin_is_digital(pc | (1u << 9), 0, 0), 0);
        check("pin digital by devtype", hda_pin_is_digital(pc, 0, 4), 1);
        check("pin analog", hda_pin_is_digital(pc, 0, 0), 0);
        check("presence known", hda_pin_presence_known(pc, 0), 1);
        check("presence suppressed", hda_pin_presence_known(pc, HDA_CFG_MISC_NO_PRESENCE), 0);
        check("presence trigger", hda_pin_presence_trigger(pc), 1);
        check("presence bit", hda_pin_present(HDA_PIN_SENSE_PRESENCE_DETECT), 1);
        check("presence absent", hda_pin_present(0), 0);
        check("presence unknown all-ones", hda_pin_present(0xFFFFFFFFu), 0);
    }

    {   /* labels and ordering */
        check("line out label", strcmp(hda_pin_label(0, false), "Line out") == 0, 1);
        check("speaker label", strcmp(hda_pin_label(1, false), "Speakers") == 0, 1);
        check("headphone label", strcmp(hda_pin_label(2, false), "Headphones") == 0, 1);
        check("spdif label", strcmp(hda_pin_label(4, true), "S/PDIF output") == 0, 1);
        check("digital label", strcmp(hda_pin_label(5, true), "Digital output") == 0, 1);
        check("hdmi label", strcmp(hda_pin_label(14, true), "HDMI/DP output") == 0, 1);
        check("line out kind", strcmp(hda_pin_kind(0), "line out") == 0, 1);
        check("present headphones win over unconnected line out",
              hda_pin_rank(2, false, true, true) < hda_pin_rank(0, true, true, false), 1);
        check("present headphones win over fixed speaker",
              hda_pin_rank(2, false, true, true) < hda_pin_rank(1, false, false, true), 1);
        check("unconnected line out kept ahead of unconnected speaker",
              hda_pin_rank(0, true, true, false) < hda_pin_rank(1, true, true, false), 1);
        check("usable line out ahead of usable headphones",
              hda_pin_rank(0, false, false, true) < hda_pin_rank(2, false, false, true), 1);
        check("unconnected speaker last",
              hda_pin_rank(1, true, false, false) > hda_pin_rank(2, false, false, true), 1);
        check("present overrides unconnected",
              hda_pin_rank(1, true, true, true) < hda_pin_rank(1, true, false, false), 1);
    }

    {   /* verb encodings fixed: selector index without bit 7, extended format/amp */
        uint32_t sel = hda_verb_set_conn_sel(0x14, 5);
        check("conn select is index only", sel == HDA_VERB_STD(HDA_VERB_SET_CONNECTION_SELECT, 5), 1);
        check("conn select bit 7 clear", (sel & 0x80u) == 0, 1);
        uint32_t f44 = hda_verb_set_conv_format(2, 0, 44100, 16, 2);
        check("conv format extended verb", (f44 >> 16) == 0x2 && (f44 & 0xFFFF) == ((1u << 14) | (1u << 4) | 1u), 1);
        uint32_t f96 = hda_verb_set_conv_format(2, 0, 96000, 24, 2);
        check("conv format 96k 24-bit", (f96 & 0xFFFF) == ((1u << 11) | (3u << 4) | 1u), 1);
        uint32_t f8 = hda_verb_set_conv_format(2, 0, 8000, 8, 2);
        check("conv format 8k 8-bit", (f8 & 0xFFFF) == ((5u << 8) | 1u), 1);
        uint32_t f6 = hda_verb_set_conv_format(2, 0, 48000, 16, 6);
        check("conv format 6 channels", (f6 & 0xFFFF) == ((1u << 4) | 5u), 1);
        uint32_t amp = hda_verb_set_amp_gain(2, 0, 0, true, true, true, false);
        check("amp gain extended verb", (amp >> 16) == 0x3 && (amp & 0xFFFF) == ((1u << 15) | (1u << 13) | (1u << 12)), 1);
        uint32_t iamp = hda_verb_set_amp_gain(2, 3, 0x20, false, true, false, false);
        check("input amp index encoding", (iamp & 0xFFFF) == ((1u << 14) | (3u << 8) | (1u << 13) | 0x20), 1);
        uint32_t gamp = hda_verb_get_amp_gain(2, 0, true, true);
        check("get amp extended verb", (gamp >> 16) == 0xB && (gamp & 0xFFFF) == ((1u << 15) | (1u << 13)), 1);
        check("pin ctrl payload", (hda_verb_set_pin_ctrl(3, HDA_PIN_OUT_ENABLE | HDA_PIN_HP_ENABLE) & 0xFFu) == 0xC0u, 1);
        check("pin sense set verb", hda_verb_set_pin_sense(3, 0) == HDA_VERB_STD(HDA_VERB_SET_PIN_SENSE, 0), 1);
    }

    {   /* capability/response macros corrected */
        check("wcap proc bit", HDA_WCAP_PROC_WIDGET == (1u << 6), 1);
        check("wcap unsol bit", HDA_WCAP_UNSOL_CAPABLE == (1u << 7), 1);
        check("wcap conn bit", HDA_WCAP_CONN_LIST == (1u << 8), 1);
        check("wcap digital bit", HDA_WCAP_DIGITAL == (1u << 9), 1);
        check("wcap power bit", HDA_WCAP_POWER_CNTL == (1u << 10), 1);
        check("power actual bits", HDA_PWR_RESP_ACTUAL(0x20) == 2, 1);
        check("power error bit", HDA_PWR_RESP_ERROR(1u << 8) == 1, 1);
        check("power clock-stop bit", HDA_PWR_RESP_CLK_STOP(1u << 9) == 1, 1);
        check("format response channels", HDA_FMT_CHANNELS((1u << 4) | 1u) == 2, 1);
        check("format response bits", HDA_FMT_BITS(1u << 4) == 1, 1);
        check("format response divisor", HDA_FMT_DIV(5u << 8) == 5, 1);
        check("format response multiplier", HDA_FMT_MULT(2u << 11) == 2, 1);
        check("format response base", HDA_FMT_BASE(1u << 14) == 1, 1);
        check("cfg location shift", HDA_CFG_LOCATION_SHIFT == 24, 1);
        check("cfg color shift", HDA_CFG_COLOR_SHIFT == 12, 1);
        check("cfg misc shift", HDA_CFG_MISC_SHIFT == 8, 1);
        check("vref 80 value", HDA_PIN_VREF_80 == (4u << 0), 1);
        check("vref 100 value", HDA_PIN_VREF_100 == (5u << 0), 1);
    }

    if (fails) { printf("%d check(s) failed\n", fails); return 1; }
    printf("HDA routing/verb tests: %d checks, 0 failures\n", checks);
    return 0;
}
