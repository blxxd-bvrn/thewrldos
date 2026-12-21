/* Pure HDA routing helpers shared by the kernel HDA driver and host tests.
 * They do no I/O: connection-list expansion, config-default decoding, jack
 * presence rules and endpoint naming/ordering. */
#ifndef HDA_ROUTE_H
#define HDA_ROUTE_H
#include "types.h"
#include "hda_verbs.h"

/* Expand the raw connection-list entries read from GET_CONNECTION_LIST.
 * `raw` holds `n` entries (8-bit short form or 16-bit long form). A range
 * entry has bit 7 (short) or bit 15 (long) set; the next entry is the end of
 * the range and every NID in between is a valid connection. Returns the
 * number written to `out`, at most `out_max`. */
int hda_connlist_expand(const uint16_t *raw, int n, bool lng, uint16_t *out, int out_max);

/* Config-default helpers. */
bool hda_cfg_valid(uint32_t cfg);
int  hda_cfg_devtype(uint32_t cfg);
int  hda_cfg_connectivity(uint32_t cfg);
bool hda_cfg_no_presence(uint32_t cfg);

/* Pin capability helpers. */
bool hda_pin_is_output(uint32_t pcaps);
/* `pcaps` is the Pin Capabilities parameter (0x0C); `wcaps` is the Audio
 * Widget Capabilities parameter (0x09), whose bit 9 is the digital flag.
 * Pin-capabilities bit 7 marks HDMI/DP pins. Pin-capabilities bit 9 is a VREF
 * capability bit, not a digital flag. */
bool hda_pin_is_digital(uint32_t pcaps, uint32_t wcaps, int devtype);
bool hda_pin_presence_known(uint32_t pcaps, uint32_t cfg);
bool hda_pin_presence_trigger(uint32_t pcaps);
bool hda_pin_present(uint32_t sense);

/* Endpoint labels and ordering. */
const char *hda_pin_kind(int devtype);
const char *hda_pin_label(int devtype, bool digital);
/* lower is better: line-out is always kept and comes first; connected pins
 * follow by device type; unconnected non-line-out pins are last. */
int hda_pin_rank(int devtype, bool unconnected, bool present_known, bool present);
#endif
