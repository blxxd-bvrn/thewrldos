/* Pure HDA routing helpers; see hda_route.h. */
#include "hda_route.h"

int hda_connlist_expand(const uint16_t *raw, int n, bool lng, uint16_t *out, int out_max)
{
    if (!raw || !out || n <= 0 || out_max <= 0) return 0;
    int count = 0;
    int mask = lng ? 0x7FFF : 0x7F;
    int rbit = lng ? 0x8000 : 0x80;
    for (int i = 0; i < n && count < out_max; ) {
        int v = raw[i] & 0xFFFF;
        if (v & rbit) {
            if (i + 1 >= n) break;                       /* dangling range start */
            int lo = v & mask, hi = raw[i + 1] & mask;
            if (hi < lo) { int t = lo; lo = hi; hi = t; }
            for (int x = lo; x <= hi && count < out_max; x++) out[count++] = (uint16_t)x;
            i += 2;
        } else {
            out[count++] = (uint16_t)(v & mask);
            i++;
        }
    }
    return count;
}

bool hda_cfg_valid(uint32_t cfg)
{
    return cfg != 0 && cfg != 0xFFFFFFFFu;
}

int hda_cfg_devtype(uint32_t cfg)
{
    return (int)((cfg >> HDA_CFG_DEVICE_SHIFT) & HDA_CFG_DEVICE_MASK);
}

int hda_cfg_connectivity(uint32_t cfg)
{
    return (int)((cfg >> 30) & HDA_CFG_PORT_CONNECT_MASK);
}

bool hda_cfg_no_presence(uint32_t cfg)
{
    return (cfg & HDA_CFG_MISC_NO_PRESENCE) != 0;
}

bool hda_pin_is_output(uint32_t pcaps)
{
    return (pcaps & (1u << 4)) != 0;                     /* PDCAP_OUT */
}

bool hda_pin_is_digital(uint32_t pcaps, uint32_t wcaps, int devtype)
{
    return devtype == HDA_CFG_DEVICE_SPDIF_OUT ||
           devtype == HDA_CFG_DEVICE_DIGITAL_OUT ||
           (pcaps & (1u << 7)) != 0 ||                   /* PDCAP_HDMI */
           (wcaps & HDA_WCAP_DIGITAL) != 0;
}

bool hda_pin_presence_known(uint32_t pcaps, uint32_t cfg)
{
    return (pcaps & (1u << 2)) != 0 &&                  /* PDCAP_PRES_DETECT */
           !hda_cfg_no_presence(cfg);
}

bool hda_pin_presence_trigger(uint32_t pcaps)
{
    return (pcaps & (1u << 1)) != 0;                    /* PDCAP_TRIG_REQ */
}

bool hda_pin_present(uint32_t sense)
{
    if (sense == 0 || sense == 0xFFFFFFFFu) return false;
    return (sense & HDA_PIN_SENSE_PRESENCE_DETECT) != 0;
}

const char *hda_pin_kind(int devtype)
{
    static const char *k[16] = {
        "line out", "speaker", "headphones", "CD", "S/PDIF out", "digital out",
        "modem line", "modem handset", "line in", "aux", "mic", "telephony",
        "S/PDIF in", "digital in", "other", "other"
    };
    return k[devtype & 15];
}

const char *hda_pin_label(int devtype, bool digital)
{
    switch (devtype & 15) {
    case 0: return "Line out";
    case 1: return "Speakers";
    case 2: return "Headphones";
    case 3: return "CD";
    case 4: return "S/PDIF output";
    case 5: return "Digital output";
    case 6: return "Modem line";
    case 7: return "Modem handset";
    case 8: return "Line in";
    case 9: return "Aux";
    case 10: return "Mic";
    case 11: return "Telephony";
    case 12: return "S/PDIF input";
    case 13: return "Digital input";
    default: return digital ? "HDMI/DP output" : "Other";
    }
}

int hda_pin_rank(int devtype, bool unconnected, bool present_known, bool present)
{
    bool usable = present_known ? present : !unconnected;
    int type = devtype & 15;
    if (usable && present_known && present) {
        /* Jack presence says something is plugged in: headphones win over
         * line out, speakers and other outputs. */
        int order = type == 2 ? 0 : type == 0 ? 1 : type == 1 ? 2 : 3;
        return order;
    }
    if (usable) {
        /* Fixed/unknown-connection outputs: line out first, then headphones
         * (so a laptop headphone jack without presence detect beats its fixed
         * speaker), speakers and the rest. */
        int order = type == 0 ? 0 : type == 2 ? 1 : type == 1 ? 2 : 3;
        return 10 + order;
    }
    /* Unconnected pins stay listed, but only after usable outputs. Line out is
     * always retained ahead of other unconnected pins. */
    if (type == 0) return 20;
    int order = type == 1 ? 0 : type == 2 ? 1 : 2;
    return 30 + order;
}
