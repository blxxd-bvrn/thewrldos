/* Intel HDA Verb Definitions and Helpers
 *
 * Based on Intel High Definition Audio Specification 1.0a
 * Verb format: [31:28] CAD | [27:20] NID | [19:0] verb+payload
 *   Standard verbs: [19:8] = 12-bit verb, [7:0] = 8-bit payload
 *   Extended verbs: [19:16] = 4-bit verb, [15:0] = 16-bit payload
 */

#ifndef _HDA_VERBS_H_
#define _HDA_VERBS_H_

#include <stdint.h>

/* ========================================================================
 * Verb IDs (Intel HDA Spec Section 7.3)
 * ======================================================================== */

/* Root / Function Group verbs */
#define HDA_VERB_GET_PARAMETERS         0xF00
#define HDA_VERB_GET_CONNECTION_LIST    0xF02
#define HDA_VERB_GET_POWER_STATE        0xF05
#define HDA_VERB_SET_POWER_STATE        0x705
#define HDA_VERB_GET_CONNECTION_SELECT  0xF01
#define HDA_VERB_SET_CONNECTION_SELECT  0x701
#define HDA_VERB_GET_CONVERTER_FORMAT   0xA00
#define HDA_VERB_SET_CONVERTER_FORMAT   0x200
#define HDA_VERB_GET_CONVERTER_STREAM   0xF06
#define HDA_VERB_SET_CONVERTER_STREAM   0x706
#define HDA_VERB_GET_CHANNEL_COUNT      0xF2D
#define HDA_VERB_SET_CHANNEL_COUNT      0x72D
#define HDA_VERB_GET_PIN_WIDGET_CTRL    0xF07
#define HDA_VERB_SET_PIN_WIDGET_CTRL    0x707
#define HDA_VERB_GET_UNSOLICITED_RESP   0xF08
#define HDA_VERB_SET_UNSOLICITED_RESP   0x708
#define HDA_VERB_GET_PIN_SENSE          0xF09
#define HDA_VERB_SET_PIN_SENSE          0x709
#define HDA_VERB_SET_PIN_EAPD_BTL       0x70C
#define HDA_VERB_GET_BEEP_GEN           0xF0A
#define HDA_VERB_SET_BEEP_GEN           0x70A
#define HDA_VERB_GET_EAPD_BTL           0xF0C
#define HDA_VERB_GET_CONFIG_DEFAULT     0xF1C
#define HDA_VERB_SET_CONFIG_DEFAULT_0   0x71C
#define HDA_VERB_SET_CONFIG_DEFAULT_1   0x71D
#define HDA_VERB_SET_CONFIG_DEFAULT_2   0x71E
#define HDA_VERB_SET_CONFIG_DEFAULT_3   0x71F
#define HDA_VERB_GET_SUBSYSTEM_ID       0xF20
#define HDA_VERB_SET_SUBSYSTEM_ID       0x720

/* Amplifier verbs */
#define HDA_VERB_GET_AMP_GAIN_MUTE      0xB00
#define HDA_VERB_SET_AMP_GAIN_MUTE      0x300
#define HDA_VERB_GET_IN_AMP_CAPS        0x0D
#define HDA_VERB_GET_OUT_AMP_CAPS       0x12
#define HDA_VERB_GET_CONVERTER_CAPS     0x0A

/* Digital / HDMI/DP verbs */
#define HDA_VERB_GET_DIGITAL_CONV_CTRL  0xF0D
#define HDA_VERB_SET_DIGITAL_CONV_CTRL  0x70D
#define HDA_VERB_GET_DIP_SIZE           0xF30
#define HDA_VERB_SET_DIP_INDEX          0x730
#define HDA_VERB_SET_DIP_DATA           0x731
#define HDA_VERB_SET_DIP_XMIT_CTRL      0x732
#define HDA_VERB_GET_DIP_DATA           0xF31
#define HDA_VERB_GET_HDMI_PIN_CTRL      0xF34
#define HDA_VERB_SET_HDMI_PIN_CTRL      0x734

/* Processing verbs */
#define HDA_VERB_GET_COEFF_INDEX        0xD00
#define HDA_VERB_SET_COEFF_INDEX        0x500
#define HDA_VERB_GET_PROC_COEFF         0xC00
#define HDA_VERB_SET_PROC_COEFF         0x400
#define HDA_VERB_GET_PROC_STATE         0xF03
#define HDA_VERB_SET_PROC_STATE         0x703

/* ========================================================================
 * Parameter IDs (for GET_PARAMETERS verb 0xF00)
 * ======================================================================== */
#define HDA_PARAM_VENDOR_ID             0x00
#define HDA_PARAM_REVISION_ID           0x02
#define HDA_PARAM_SUBORDINATE_NODE_COUNT 0x04
#define HDA_PARAM_FUNCTION_GROUP_TYPE   0x05
#define HDA_PARAM_AUDIO_FUNC_CAPS       0x08
#define HDA_PARAM_AUDIO_WIDGET_CAPS     0x09
#define HDA_PARAM_IN_AMP_CAPS           0x0D
#define HDA_PARAM_OUT_AMP_CAPS          0x12
#define HDA_PARAM_CONVERTER_CAPS        0x0A
#define HDA_PARAM_CONNECTION_LIST       0x0E
#define HDA_PARAM_SUPPCFG               0x0F
#define HDA_PARAM_POWER_STATE           0x05
#define HDA_PARAM_PROCESSING_CAPS       0x10
#define HDA_PARAM_GPIO_CAPS             0x11
#define HDA_PARAM_VOLUME_KNOB_CAPS      0x13

/* ========================================================================
 * Widget Types (from Audio Widget Capabilities parameter 0x09)
 * ======================================================================== */
#define HDA_WIDGET_OUTPUT_CONVERTER     0
#define HDA_WIDGET_INPUT_CONVERTER      1
#define HDA_WIDGET_MIXER                2
#define HDA_WIDGET_SELECTOR             3
#define HDA_WIDGET_PIN_COMPLEX          4
#define HDA_WIDGET_POWER_WIDGET         5
#define HDA_WIDGET_VOLUME_KNOB          6
#define HDA_WIDGET_BEEP_GENERATOR       7
#define HDA_WIDGET_VENDOR_DEFINED       15

/* ========================================================================
 * Pin Widget Control bits (verb 0x707/0xF07)
 * ======================================================================== */
#define HDA_PIN_VREF_HIZ                (0 << 0)
#define HDA_PIN_VREF_50                 (1 << 0)
#define HDA_PIN_VREF_GND                (2 << 0)
#define HDA_PIN_VREF_80                 (4 << 0)
#define HDA_PIN_VREF_100                (5 << 0)
#define HDA_PIN_IN_ENABLE               (1 << 5)
#define HDA_PIN_OUT_ENABLE              (1 << 6)
#define HDA_PIN_HP_ENABLE               (1 << 7)
#define HDA_PIN_VREF_MASK               0x7

/* ========================================================================
 * Pin Sense bits (verb 0xF09)
 * ======================================================================== */
#define HDA_PIN_SENSE_PRESENCE_DETECT   (1 << 31)
#define HDA_PIN_SENSE_IMPEDANCE_MASK    0xFFFF

/* ========================================================================
 * Power State bits (verb 0x705/0xF05)
 * ======================================================================== */
#define HDA_POWER_D0                    0x00
#define HDA_POWER_D1                    0x01
#define HDA_POWER_D2                    0x02
#define HDA_POWER_D3                    0x03
#define HDA_POWER_ACTUAL_MASK           0xF
#define HDA_POWER_SETTINGS_MASK         0xF
#define HDA_POWER_CLK_STOP_OK           (1 << 4)
#define HDA_POWER_ERROR                 (1 << 7)

/* ========================================================================
 * Connection Select bits (verb 0x701/0xF01)
 * ======================================================================== */
#define HDA_CONN_SELECT_INDEX_MASK      0x7F
#define HDA_CONN_SELECT_CONNECTED       (1 << 7)

/* ========================================================================
 * Converter Stream/Channel bits (verb 0x706/0xF06)
 * ======================================================================== */
#define HDA_CONV_STREAM_MASK            0xF
#define HDA_CONV_CHANNEL_MASK           0xF
#define HDA_CONV_STREAM_SHIFT           4
#define HDA_CONV_CHANNEL_SHIFT          0

/* ========================================================================
 * Converter Format bits (verb 0x200/0xA00)
 * ======================================================================== */
#define HDA_FORMAT_STREAM_TYPE_PCM      0
#define HDA_FORMAT_STREAM_TYPE_NON_PCM  1
#define HDA_FORMAT_SAMPLE_RATE_48K      0x0
#define HDA_FORMAT_SAMPLE_RATE_44K      0x1
#define HDA_FORMAT_SAMPLE_RATE_32K      0x2
#define HDA_FORMAT_SAMPLE_RATE_22K      0x3
#define HDA_FORMAT_SAMPLE_RATE_11K      0x4
#define HDA_FORMAT_SAMPLE_RATE_16K      0x5
#define HDA_FORMAT_SAMPLE_RATE_8K       0x6
#define HDA_FORMAT_SAMPLE_RATE_96K      0x7
#define HDA_FORMAT_SAMPLE_RATE_192K     0x8
#define HDA_FORMAT_SAMPLE_RATE_176K     0x9
#define HDA_FORMAT_SAMPLE_RATE_88K      0xA
#define HDA_FORMAT_SAMPLE_RATE_MASK     0xF
#define HDA_FORMAT_BITS_8               0x0
#define HDA_FORMAT_BITS_16              0x1
#define HDA_FORMAT_BITS_20              0x2
#define HDA_FORMAT_BITS_24              0x3
#define HDA_FORMAT_BITS_32              0x4
#define HDA_FORMAT_BITS_MASK            0x7
#define HDA_FORMAT_BITS_SHIFT           4
#define HDA_FORMAT_CHANNELS_MASK        0xF
#define HDA_FORMAT_CHANNELS_SHIFT       0
#define HDA_FORMAT_DIV_MASK             0x7
#define HDA_FORMAT_DIV_SHIFT            8
#define HDA_FORMAT_MULT_MASK            0x7
#define HDA_FORMAT_MULT_SHIFT           11
#define HDA_FORMAT_BASE_48K             0
#define HDA_FORMAT_BASE_44K             (1 << 14)
#define HDA_FORMAT_BASE                 (1 << 14)
#define HDA_FORMAT_NON_PCM              (1 << 15)

/* ========================================================================
 * DIP Transmission Control (verb 0x732)
 * ======================================================================== */
#define HDA_DIP_DISABLE                 0x00
#define HDA_DIP_TRANSMIT                0xC0
#define HDA_DIP_BEST_EFFORT             0x80

/* ========================================================================
 * EAPD/BTL bits (verb 0x70C/0xF0C)
 * ======================================================================== */
#define HDA_EAPD_BTL_EAPD               (1 << 1)
#define HDA_EAPD_BTL_DP                 (1 << 2)

/* ========================================================================
 * Unsolicited Response bits (verb 0x708/0xF08)
 * ======================================================================== */
#define HDA_UNSOL_ENABLE                (1 << 7)
#define HDA_UNSOL_TAG_MASK              0x3F

/* ========================================================================
 * Configuration Default (verb 0xF1C/0x71C-0x71F)
 * ======================================================================== */
#define HDA_CFG_PORT_CONNECT_MASK       0x3
#define HDA_CFG_PORT_CONNECT_JACK       0x0
#define HDA_CFG_PORT_CONNECT_NONE       0x1
#define HDA_CFG_PORT_CONNECT_FIXED      0x2
#define HDA_CFG_PORT_CONNECT_BOTH       0x3
#define HDA_CFG_LOCATION_MASK           0x3F
#define HDA_CFG_LOCATION_SHIFT          24
#define HDA_CFG_DEVICE_MASK             0xF
#define HDA_CFG_DEVICE_SHIFT            20
#define HDA_CFG_DEVICE_LINE_OUT         0x0
#define HDA_CFG_DEVICE_SPEAKER          0x1
#define HDA_CFG_DEVICE_HP_OUT           0x2
#define HDA_CFG_DEVICE_CD               0x3
#define HDA_CFG_DEVICE_SPDIF_OUT        0x4
#define HDA_CFG_DEVICE_DIGITAL_OUT      0x5
#define HDA_CFG_DEVICE_MODEM_LINE       0x6
#define HDA_CFG_DEVICE_MODEM_HAND       0x7
#define HDA_CFG_DEVICE_LINE_IN          0x8
#define HDA_CFG_DEVICE_AUX              0x9
#define HDA_CFG_DEVICE_MIC_IN           0xA
#define HDA_CFG_DEVICE_TELEPHONY        0xB
#define HDA_CFG_DEVICE_SPDIF_IN         0xC
#define HDA_CFG_DEVICE_DIGITAL_IN       0xD
#define HDA_CFG_DEVICE_OTHER            0xE
#define HDA_CFG_DEVICE_OTHER2           0xF
#define HDA_CFG_CONN_TYPE_MASK          0xF
#define HDA_CFG_CONN_TYPE_SHIFT         16
#define HDA_CFG_CONN_TYPE_JACK          0x0
#define HDA_CFG_CONN_TYPE_NONE          0x1
#define HDA_CFG_CONN_TYPE_FIXED         0x2
#define HDA_CFG_CONN_TYPE_BOTH          0x3
#define HDA_CFG_COLOR_MASK              0xF
#define HDA_CFG_COLOR_SHIFT             12
#define HDA_CFG_MISC_MASK               0xF
#define HDA_CFG_MISC_SHIFT              8
#define HDA_CFG_MISC_NO_PRESENCE        (1 << 8)

/* ========================================================================
 * Verb Encoding Helpers
 * ======================================================================== */

/* Standard verb: 12-bit verb ID + 8-bit payload */
#define HDA_VERB_STD(verb, payload)     (((uint32_t)(verb) << 8) | ((payload) & 0xFF))

/* Extended verb: 4-bit verb ID + 16-bit payload */
#define HDA_VERB_EXT(verb, payload)     (((uint32_t)(verb) << 16) | ((payload) & 0xFFFF))

/* Build full command for CORB/RIRB or immediate interface:
 * [31:28] CAD | [27:20] NID | [19:0] verb+payload */
#define HDA_CMD(cad, nid, verb_payload) \
    ((((uint32_t)(cad) & 0xF) << 28) | \
     (((uint32_t)(nid) & 0xFF) << 20) | \
     ((verb_payload) & 0xFFFFF))

/* GET vs SET: GET verbs have MSB of verb ID set (0xFxx, 0xCxx, 0xAxx, 0xBxx, 0xDxx)
 * SET verbs have MSB clear (0x7xx, 0x3xx, 0x2xx, 0x4xx, 0x5xx) */
#define HDA_IS_GET_VERB(verb)           ((verb) & 0x8000)
#define HDA_GET_TO_SET(verb)            ((verb) & ~0x8000)  /* e.g., 0xF00 -> 0x700 */
#define HDA_SET_TO_GET(verb)            ((verb) | 0x8000)   /* e.g., 0x700 -> 0xF00 */

/* ========================================================================
 * Response Parsing Helpers
 * ======================================================================== */

/* Power state response: setting bits 3:0, actual bits 7:4, error bit 8,
 * clock-stop-OK bit 9, setting-reset bit 10. */
#define HDA_PWR_RESP_STATE(r)           ((r) & 0xF)
#define HDA_PWR_RESP_ACTUAL(r)          (((r) >> 4) & 0xF)
#define HDA_PWR_RESP_ERROR(r)           (((r) >> 8) & 1)
#define HDA_PWR_RESP_CLK_STOP(r)        (((r) >> 9) & 1)
#define HDA_PWR_RESP_SETTING_RESET(r)   (((r) >> 10) & 1)

/* Connection list response */
#define HDA_CONNLIST_LONG_FORM(r)       ((r) >> 31) & 1
#define HDA_CONNLIST_COUNT(r)           ((r) & 0x7F)
#define HDA_CONNLIST_ENTRY(r, idx)      ((r) >> ((idx) * 4)) & 0xF  /* for long form */

/* Pin sense response */
#define HDA_PIN_SENSE_PD(r)             ((r) >> 31) & 1
#define HDA_PIN_SENSE_IMPEDANCE(r)      ((r) & 0xFFFF)

/* Connection select response */
#define HDA_CONNSEL_INDEX(r)            ((r) & 0x7F)
#define HDA_CONNSEL_CONNECTED(r)        ((r) >> 7) & 1

/* Converter stream/channel response */
#define HDA_CONV_STREAM(r)              ((r) >> 4) & 0xF
#define HDA_CONV_CHANNEL(r)             (r) & 0xF

/* Converter format response (bits: channels-1 3:0, sample size 6:4,
 * divisor 10:8, multiplier 13:11, base 14, type 15). */
#define HDA_FMT_STREAM_TYPE(r)          (((r) >> 15) & 1)
#define HDA_FMT_BASE(r)                 (((r) >> 14) & 1)
#define HDA_FMT_MULT(r)                 (((r) >> 11) & 0x7)
#define HDA_FMT_DIV(r)                  (((r) >> 8) & 0x7)
#define HDA_FMT_BITS(r)                 (((r) >> 4) & 0x7)
#define HDA_FMT_CHANNELS(r)             (((r) & 0xF) + 1)

/* Unsolicited response */
#define HDA_UNSOL_TAG(r)                ((r) & 0x3F)
#define HDA_UNSOL_ENABLED(r)            ((r) >> 7) & 1
#define HDA_UNSOL_NID(r)                ((r) >> 8) & 0xFF

/* Amplifier response */
#define HDA_AMP_GAIN(r)                 ((r) & 0x7F)
#define HDA_AMP_MUTE(r)                 ((r) >> 7) & 1
#define HDA_AMP_STEPS(r)                ((r) >> 8) & 0x7F
#define HDA_AMP_OFFSET(r)               (r) & 0x7F
#define HDA_AMP_STEP_SIZE(r)            ((r) >> 16) & 0x7F

/* ========================================================================
 * Common Verb Construction Functions
 * ======================================================================== */

static inline uint32_t hda_verb_get_param(int param) {
    return HDA_VERB_STD(HDA_VERB_GET_PARAMETERS, param);
}

static inline uint32_t hda_verb_set_power(int nid, int state) {
    return HDA_VERB_STD(HDA_VERB_SET_POWER_STATE, state);
}

static inline uint32_t hda_verb_get_power(int nid) {
    return HDA_VERB_STD(HDA_VERB_GET_POWER_STATE, 0);
}

static inline uint32_t hda_verb_set_conn_sel(int nid, int index) {
    (void)nid;
    return HDA_VERB_STD(HDA_VERB_SET_CONNECTION_SELECT, index & HDA_CONN_SELECT_INDEX_MASK);
}

static inline uint32_t hda_verb_get_conn_sel(int nid) {
    return HDA_VERB_STD(HDA_VERB_GET_CONNECTION_SELECT, 0);
}

static inline uint32_t hda_verb_set_pin_ctrl(int nid, uint8_t ctrl) {
    return HDA_VERB_STD(HDA_VERB_SET_PIN_WIDGET_CTRL, ctrl);
}

static inline uint32_t hda_verb_get_pin_ctrl(int nid) {
    return HDA_VERB_STD(HDA_VERB_GET_PIN_WIDGET_CTRL, 0);
}

static inline uint32_t hda_verb_get_pin_sense(int nid) {
    (void)nid;
    return HDA_VERB_STD(HDA_VERB_GET_PIN_SENSE, 0);
}

static inline uint32_t hda_verb_set_pin_sense(int nid, int index) {
    (void)nid;
    return HDA_VERB_STD(HDA_VERB_SET_PIN_SENSE, index & 0x7F);
}

static inline uint32_t hda_verb_set_conv_stream(int nid, int stream, int channel) {
    return HDA_VERB_STD(HDA_VERB_SET_CONVERTER_STREAM,
        ((stream & HDA_CONV_STREAM_MASK) << HDA_CONV_STREAM_SHIFT) |
        ((channel & HDA_CONV_CHANNEL_MASK) << HDA_CONV_CHANNEL_SHIFT));
}

static inline uint16_t hda_format_rate_bits(int rate) {
    switch (rate) {
    case 8000:   return (0 << 14) | (0 << 11) | (5 << 8);   /* 48 / 6 */
    case 11025:  return (1 << 14) | (0 << 11) | (3 << 8);   /* 44.1 / 4 */
    case 16000:  return (0 << 14) | (0 << 11) | (2 << 8);   /* 48 / 3 */
    case 22050:  return (1 << 14) | (0 << 11) | (1 << 8);   /* 44.1 / 2 */
    case 32000:  return (0 << 14) | (1 << 11) | (2 << 8);   /* 48 * 2 / 3 */
    case 44100:  return (1 << 14);                          /* 44.1 */
    case 48000:  return 0;                                  /* 48 */
    case 88200:  return (1 << 14) | (1 << 11);              /* 44.1 * 2 */
    case 96000:  return (1 << 11);                          /* 48 * 2 */
    default:     return 0;                                  /* 48 kHz */
    }
}

static inline uint32_t hda_verb_set_conv_format(int nid, int stream_type, int rate, int bits, int channels) {
    (void)nid;
    int b = bits == 8 ? 0 : bits == 16 ? 1 : bits == 20 ? 2 : bits == 24 ? 3 : bits == 32 ? 4 : 1;
    int ch = channels > 0 ? channels - 1 : 0;
    uint16_t fmt = (uint16_t)(hda_format_rate_bits(rate) |
                              ((b & HDA_FORMAT_BITS_MASK) << HDA_FORMAT_BITS_SHIFT) |
                              (ch & HDA_FORMAT_CHANNELS_MASK));
    if (stream_type) fmt |= HDA_FORMAT_NON_PCM;
    return HDA_VERB_EXT(0x2, fmt);
}

static inline uint32_t hda_verb_get_conv_format(int nid) {
    (void)nid;
    return HDA_VERB_EXT(0xA, 0);
}

static inline uint32_t hda_verb_set_unsolicited(int nid, bool enable, int tag) {
    return HDA_VERB_STD(HDA_VERB_SET_UNSOLICITED_RESP,
        (enable ? HDA_UNSOL_ENABLE : 0) | (tag & HDA_UNSOL_TAG_MASK));
}

static inline uint32_t hda_verb_set_amp_gain(int nid, int index, int gain, bool output, bool left, bool right, bool mute) {
    uint32_t payload = 0;
    if (output) payload |= (1 << 15);                    /* output amp: bit 14 must be clear */
    else if (index >= 0) payload |= (1 << 14) | ((index & 0xF) << 8);
    if (left) payload |= (1 << 13);
    if (right) payload |= (1 << 12);
    if (mute) payload |= (1 << 7);
    payload |= (gain & 0x7F);
    (void)nid;
    return HDA_VERB_EXT(0x3, payload);
}

static inline uint32_t hda_verb_get_amp_gain(int nid, int index, bool output, bool left) {
    uint32_t payload = 0;
    if (output) payload |= (1 << 15);                    /* output amp: bit 14 must be clear */
    else if (index >= 0) payload |= (1 << 14) | ((index & 0xF) << 8);
    if (left) payload |= (1 << 13);
    (void)nid;
    return HDA_VERB_EXT(0xB, payload);
}

static inline uint32_t hda_verb_set_dip(int nid, int index, int data) {
    /* First set index via 0x730, then data via 0x731 */
    return HDA_VERB_STD(HDA_VERB_SET_DIP_DATA, data & 0xFF);
}

static inline uint32_t hda_verb_set_dip_xmit(int nid, bool enable, bool best_effort) {
    return HDA_VERB_STD(HDA_VERB_SET_DIP_XMIT_CTRL,
        (enable ? HDA_DIP_TRANSMIT : HDA_DIP_DISABLE) | (best_effort ? HDA_DIP_BEST_EFFORT : 0));
}

static inline uint32_t hda_verb_set_eapd(int nid, bool eapd, bool dp) {
    return HDA_VERB_STD(HDA_VERB_SET_PIN_EAPD_BTL,
        (eapd ? HDA_EAPD_BTL_EAPD : 0) | (dp ? HDA_EAPD_BTL_DP : 0));
}

static inline uint32_t hda_verb_get_config_default(int nid) {
    return HDA_VERB_STD(HDA_VERB_GET_CONFIG_DEFAULT, 0);
}

static inline uint32_t hda_verb_set_config_default(int nid, int word, uint32_t value) {
    return HDA_VERB_STD(HDA_VERB_SET_CONFIG_DEFAULT_0 + word, value & 0xFF);
}

/* ========================================================================
 * Audio Function Group Type (from param 0x05)
 * ======================================================================== */
#define HDA_AFG_TYPE_AUDIO              1
#define HDA_AFG_TYPE_MODEM              2

/* ========================================================================
 * Audio Widget Capabilities (param 0x09) bit fields
 * ======================================================================== */
#define HDA_WCAP_STEREO                 (1 << 0)
#define HDA_WCAP_IN_AMP                 (1 << 1)
#define HDA_WCAP_OUT_AMP                (1 << 2)
#define HDA_WCAP_AMP_PARAM_OVERRIDE     (1 << 3)
#define HDA_WCAP_FORMAT_OVERRIDE        (1 << 4)
#define HDA_WCAP_STRIP_CAPABLE          (1 << 5)
#define HDA_WCAP_PROC_WIDGET            (1 << 6)
#define HDA_WCAP_UNSOL_CAPABLE          (1 << 7)
#define HDA_WCAP_CONN_LIST              (1 << 8)
#define HDA_WCAP_DIGITAL                (1 << 9)
#define HDA_WCAP_POWER_CNTL             (1 << 10)
#define HDA_WCAP_STRIPE                 (1 << 11)
#define HDA_WCAP_TYPE_SHIFT             20
#define HDA_WCAP_TYPE_MASK              0xF
#define HDA_WCAP_DELAY_SHIFT            16
#define HDA_WCAP_DELAY_MASK             0xF

static inline int hda_wcap_type(uint32_t caps) {
    return (caps >> HDA_WCAP_TYPE_SHIFT) & HDA_WCAP_TYPE_MASK;
}

static inline bool hda_wcap_has_out_amp(uint32_t caps) {
    return caps & HDA_WCAP_OUT_AMP;
}

static inline bool hda_wcap_has_in_amp(uint32_t caps) {
    return caps & HDA_WCAP_IN_AMP;
}

static inline bool hda_wcap_has_power(uint32_t caps) {
    return caps & HDA_WCAP_POWER_CNTL;
}

static inline bool hda_wcap_digital(uint32_t caps) {
    return caps & HDA_WCAP_DIGITAL;
}

static inline bool hda_wcap_has_conn_list(uint32_t caps) {
    return caps & HDA_WCAP_CONN_LIST;
}

static inline bool hda_wcap_unsol_capable(uint32_t caps) {
    return caps & HDA_WCAP_UNSOL_CAPABLE;
}

/* ========================================================================
 * Connection List Entry (param 0x0E) bit fields
 * ======================================================================== */
#define HDA_CL_LONG_FORM                (1 << 31)
#define HDA_CL_COUNT_MASK               0x7F
#define HDA_CL_ENTRY_MASK               0x7F    /* short form: 7-bit NID */
#define HDA_CL_ENTRY_LONG_MASK          0xFF    /* long form: 8-bit NID */

#endif /* _HDA_VERBS_H_ */