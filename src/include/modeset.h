/* Generic display modeset core: EDID, modes, connectors/CRTCs/planes and
 * atomic state validation/commit planning. Hardware drivers supply register
 * programming through ms_ops_t; this file has no bus or GPU dependencies. */
#ifndef MODESET_H
#define MODESET_H
#include "kernel.h"

#define MS_EDID_BYTES       128
#define MS_MAX_MODES        24
#define MS_MAX_CONNECTORS   4
#define MS_MAX_CRTCS        4
#define MS_MAX_PLANES       12

enum { MS_CONN_UNKNOWN, MS_CONN_EDP, MS_CONN_LVDS, MS_CONN_DP, MS_CONN_HDMI, MS_CONN_VGA };
enum { MS_FMT_XRGB8888 = 1, MS_FMT_XBGR8888 = 2 };

typedef struct {
    uint32_t pixel_clock_khz;
    uint16_t hdisplay, hsync_start, hsync_end, htotal;
    uint16_t vdisplay, vsync_start, vsync_end, vtotal;
    bool hsync_pos, vsync_pos, interlaced, preferred;
    char name[24];
} ms_mode_t;

typedef struct {
    char manufacturer[4];
    uint16_t product;
    uint32_t serial;
    uint8_t version, revision;
    bool digital;
    uint8_t width_cm, height_cm;
    char monitor_name[16];
    uint32_t max_pixel_clock_khz;
    uint8_t extension_count;
} ms_edid_info_t;

typedef struct {
    char name[24];
    int type;
    bool connected;
    bool has_edid;
    ms_edid_info_t info;
    ms_mode_t modes[MS_MAX_MODES];
    int nmodes;
    int preferred;
} ms_connector_t;

typedef struct {
    bool enabled;
    int connector;
    ms_mode_t mode;
    uint32_t fb;
    uint32_t fb_width, fb_height, fb_pitch;
    uint8_t format;
} ms_crtc_t;

typedef struct {
    bool enabled;
    int crtc;
    uint32_t fb;
    uint32_t src_x, src_y, src_w, src_h;
    uint32_t dst_x, dst_y, dst_w, dst_h;
    uint8_t format;
} ms_plane_t;

typedef struct {
    ms_connector_t connectors[MS_MAX_CONNECTORS];
    int nconnectors;
    ms_crtc_t crtcs[MS_MAX_CRTCS];
    int ncrtcs;
    ms_plane_t planes[MS_MAX_PLANES];
    int nplanes;
} ms_display_t;

typedef struct {
    uint32_t crtcs_changed, planes_changed, connectors_changed, modeset_mask;
    bool any;
} ms_plan_t;

typedef struct {
    const ms_display_t *current;
    ms_display_t next;
    uint32_t crtc_dirty, plane_dirty, conn_dirty;
} ms_commit_t;

typedef struct {
    void *ctx;
    bool (*check)(void *ctx, const ms_display_t *old_s, const ms_display_t *next,
                  const ms_plan_t *plan, char *err, size_t cap);
    bool (*commit)(void *ctx, const ms_display_t *old_s, const ms_display_t *next,
                   const ms_plan_t *plan, char *err, size_t cap);
    void (*rollback)(void *ctx, const ms_display_t *old_s);
} ms_ops_t;

const char *ms_connector_name(int type);
bool ms_mode_std(uint32_t width, uint32_t height, uint32_t refresh_hz, ms_mode_t *out);
uint32_t ms_mode_refresh_mhz(const ms_mode_t *m);
bool ms_mode_equal(const ms_mode_t *a, const ms_mode_t *b);
bool ms_mode_valid(const ms_mode_t *m, char *err, size_t cap);
void ms_mode_name(ms_mode_t *m);

bool ms_edid_parse(const uint8_t *data, size_t len, ms_edid_info_t *info,
                   ms_mode_t *modes, int max_modes, int *nmodes, int *preferred,
                   char *err, size_t cap);

void ms_display_init(ms_display_t *d, int ncrtcs, int nplanes, int nconnectors);
int  ms_connector_add(ms_display_t *d, const char *name, int type);
bool ms_connector_set_edid(ms_display_t *d, int idx, const uint8_t *data, size_t len,
                           char *err, size_t cap);
int  ms_connector_add_mode(ms_display_t *d, int idx, const ms_mode_t *mode);

bool ms_atomic_begin(ms_commit_t *c, const ms_display_t *current);
ms_crtc_t *ms_atomic_crtc(ms_commit_t *c, int idx);
ms_plane_t *ms_atomic_plane(ms_commit_t *c, int idx);
ms_connector_t *ms_atomic_connector(ms_commit_t *c, int idx);
bool ms_atomic_set_mode(ms_commit_t *c, int crtc, int connector, const ms_mode_t *mode,
                        uint32_t fb, uint8_t format, char *err, size_t cap);
bool ms_atomic_disable(ms_commit_t *c, int crtc);
bool ms_atomic_validate(ms_commit_t *c, ms_plan_t *plan, char *err, size_t cap);
bool ms_atomic_commit(ms_commit_t *c, ms_display_t *current, const ms_ops_t *ops,
                      ms_plan_t *plan_out, char *err, size_t cap);
#endif
