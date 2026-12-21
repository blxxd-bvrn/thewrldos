/* USB: a small host stack for the 64-bit edition. A host controller driver
 * (UHCI, OHCI, EHCI or xHCI) moves transfers; this layer enumerates devices,
 * then hands each one to a class driver: HID keyboards and mice feed the PS/2
 * input queues, and mass storage registers a SCSI disk in the block layer. */
#ifndef USB_H
#define USB_H
#include "kernel.h"
#include "hid.h"

typedef struct usb_hcd usb_hcd_t;
typedef struct usb_dev usb_dev_t;

enum { USB_KIND_NONE = 0, USB_KIND_KEYBOARD, USB_KIND_MOUSE, USB_KIND_STORAGE, USB_KIND_AUDIO };
enum { USB_AUDIO_NONE = 0, USB_AUDIO_OK, USB_AUDIO_BUSY, USB_AUDIO_NO_STREAM, USB_AUDIO_FAILED };

/* one device on a bus, after enumeration */
struct usb_dev {
    usb_hcd_t *hcd;
    int addr;
    bool low_speed;
    int speed;                                 /* 1 full, 2 low, 3 high, 4 SuperSpeed; 0 unknown */
    uint16_t vendor, product;
    uint16_t bcdusb;                           /* USB version from the device descriptor */
    uint8_t cls, subcls, proto;
    int kind;
    int ep_in, ep_out, ep_int;                 /* endpoint numbers, 0 = none */
    uint16_t maxpkt_in, maxpkt_out, maxpkt_int;
    uint8_t toggle_in, toggle_out, toggle_int;
    int iface;                                 /* the HID interface number */
    uint8_t nhid;                              /* HID interfaces the whole device has */
    bool boot;                                 /* boot protocol: the fixed report, no report ID */
    bool polls;                                /* this interface moves the endpoint; a second
                                                * interface on the same endpoint listens to it */
    bool gone;                                 /* the device was unplugged: kept only if a disk
                                                * still points at it */
    struct blkdev *disk;                       /* the block device a storage interface made */
    int ports;                                 /* a hub's port count */
    uint8_t port_tries[8];                     /* scans in a row that found no driver */
    int hub_addr, hub_port;                    /* the hub port a device was found behind */
    hid_format_t fmt;                          /* the input report, from the report descriptor */
    bool irq_seen;                             /* the interrupt endpoint has delivered a report */
    int use_control;                           /* GET_REPORT stand-in: 0 untried, 1 in use, -1 refused */
    uint32_t ctl_next;                         /* when it is asked next, 0 = not timed yet */
    int ctl_fail;                              /* GET_REPORT failures in a row */
    uint8_t last_rep[32];                      /* the last report taken, by either path */
    int last_len;                              /* so the same report is not counted twice */
    uint32_t irq_polls, irq_reports;           /* counters for the log-on screen */
    uint32_t ctl_polls, ctl_reports;
    uint8_t report[16];                        /* last HID report, for key-up detection */
    uint8_t last_btn;                          /* buttons in the last mouse report, for the log */
    uint8_t rep_usage;                         /* the key that is auto-repeating, 0 = none */
    uint32_t rep_next;                         /* when it repeats next */
    uint32_t rep_seen;                         /* when a report last confirmed it is still held */
    bool odd_report;                           /* a report of the wrong length was refused */
    uint32_t odd_n;                            /* how many reports were refused, for the log */
    uint16_t btn_presses;                      /* mouse button-down changes, for the log */
    uint32_t hub_next;                         /* when a hub's ports are asked again */
    uint8_t hub_fail;                          /* port status reads that failed in a row */
    bool seen;                                 /* has this device sent a report yet? */
    bool acted;                                /* a report has moved the pointer or pressed a key */
    int root_port, route;                      /* where it sits, for xHCI's slot context */
    int id;
    char name[64];
    bool audio_ok;                             /* USB audio stream is playing */
    uint8_t audio_state;                       /* USB_AUDIO_* state */
    char audio_why[112];                       /* why a USB audio device is not playing */
    usb_dev_t *next;
};

/* A host controller driver implements the two transfer primitives; the rest of
 * the stack is written against them. */
struct usb_hcd {
    const char *name;
    /* control transfer to endpoint 0; returns bytes transferred or -1 */
    int (*control)(usb_hcd_t *h, int addr, bool low_speed, uint8_t type, uint8_t req,
                   uint16_t value, uint16_t index, void *buf, int len);
    /* one IN or OUT transfer on a non-zero endpoint; returns bytes, -2 on a
     * time-out with the transfer still pending, or -1 on an error */
    int (*transfer)(usb_hcd_t *h, int addr, bool low_speed, int ep, bool in,
                    uint16_t maxpkt, uint8_t *toggle, void *buf, int len, int timeout_ms);
    /* reset a root port and report whether a device is attached, and its speed */
    bool (*port_reset)(usb_hcd_t *h, int port, bool *low_speed);
    /* is something still connected to this root port? read only, no reset */
    bool (*port_up)(usb_hcd_t *h, int port);
    /* the speed code of a reset root port: 1 full, 2 low, 3 high, 4 SuperSpeed.
     * 0 when unknown. May be NULL (the core then assumes full speed). */
    int (*port_speed)(usb_hcd_t *h, int port);
    /* a device appeared (root_port is 1-based, route is the hub path): xHCI has
     * to allocate a slot before endpoint 0 can be used. `hub_addr`/`hub_port`
     * are zero for a root device; `speed` is an xHCI speed code or 0 to derive
     * it from the root port. May be NULL. */
    bool (*new_device)(usb_hcd_t *h, int root_port, int route, bool low_speed,
                       int hub_addr, int hub_port, int speed);
    /* a hub was identified: xHCI has to mark its slot as a hub and program the
     * port count (and a high-speed hub's TT) before children can be reached.
     * `think_time` is the hub descriptor's 2-bit TT think time. May be NULL. */
    void (*hub_info)(usb_hcd_t *h, int addr, int ports, int think_time);
    /* a device is gone: xHCI has to disable its slot and free its rings before
     * the slot number can be used again. `addr` 0 means the device that was
     * still being enumerated. May be NULL. */
    void (*del_device)(usb_hcd_t *h, int addr);
    /* isochronous OUT (playback): open a stream on an endpoint, queue one
     * service interval's packet, and find out whether it has been sent. The
     * packet buffer must stay valid until the packet returns from iso_done.
     * `esit` is the payload actually sent per service interval: the controller
     * packs TRBs up to it, so it must be the packet size, not the pipe maximum,
     * or several packets go out in one interval and the sound bursts.
     * May be NULL (only xHCI implements them so far). */
    int (*iso_open)(usb_hcd_t *h, int addr, int ep, int maxpkt, int interval_exp, int esit);
    uint64_t (*iso_send)(usb_hcd_t *h, int addr, int ep, const void *buf, int len);
    int (*iso_done)(usb_hcd_t *h, int addr, int ep, uint64_t trb);   /* 1 done, 0 pending, <0 error (the negated completion code) */
    int ports;
    int ctl_timeout;                           /* ms for a control transfer; 0 = the default */
    uint32_t port_retry[32];                   /* when each root port is tried next */
    uint8_t port_down[32];                     /* scans in a row that found it empty */
    uint8_t port_fail[32];                     /* enumerations in a row that found no driver */
    void *priv;
};

void usb_init(void);
void usb_poll(void);                            /* poll HID devices for reports */
int usb_count(void);
usb_dev_t *usb_first(void);
const char *usb_boot_summary(void);             /* controller list and device count, for the logon screen */
int usb_has_input(void);
int usb_has_mouse(void);                        /* a USB mouse is connected */                        /* a USB keyboard or mouse was enumerated */
int usb_input_active(void);                     /* a USB report moved the pointer or pressed a key */
void usb_input_reset(void);                     /* the log-on screen asks for a fresh verdict */
const char *usb_device_summary(void);           /* "kbd@2, mouse@3*, hub@7" */
const char *usb_live_text(void);                /* per-device interrupt/GET_REPORT counters */
const char *usb_event_text(void);               /* the last few key/mouse events, with their interface */
void usb_note_controller(const pci_dev_t *pd, int ok, int ports, int connected);
int usb_undriven(int i, const char **where, uint16_t *vendor, uint16_t *product, uint8_t *cls);   /* devices with no class driver; 0 = no entry i */
void usb_diag(const char *fmt, ...);            /* last USB failures, shown on the log-on screen */
const char *usb_diag_text(void);
extern int usb_unsupported;                    /* USB controllers this kernel has no driver for */
void usb_attach(usb_hcd_t *h);                  /* a controller enumerates its root ports */
int usb_control(usb_dev_t *d, uint8_t type, uint8_t req, uint16_t value, uint16_t index, void *buf, int len);
/* the same, with a shorter wait for an answer: for a polled status read, where a
 * device that does not answer must not hold up the input for seconds */
int usb_control_t(usb_dev_t *d, uint8_t type, uint8_t req, uint16_t value, uint16_t index, void *buf,
                  int len, int timeout_ms);
int usb_in(usb_dev_t *d, int ep, uint16_t maxpkt, uint8_t *toggle, void *buf, int len, int timeout_ms);
int usb_out(usb_dev_t *d, int ep, uint16_t maxpkt, uint8_t *toggle, const void *buf, int len, int timeout_ms);

/* What a device sends, read in Rust (rust/src/usbdesc.rs, with hid.h and uac.h): the
 * interface a storage or hub driver uses, and mass storage's answers. */
typedef struct { uint8_t cls, subcls, proto; int iface, ep_int, ep_in, ep_out; uint16_t maxpkt_int, maxpkt_in, maxpkt_out; } usb_cfg_t;
/* c->cls comes in as the device descriptor's class (0: the first interface's) */
void usb_parse_config(usb_cfg_t *c, const uint8_t *cfg, int len);
int usb_csw_check(const uint8_t *csw, int n, uint32_t tag);      /* 0 passed, -2 refused (retry), -1 no valid status */
bool usb_read_capacity(const uint8_t cap[8], uint32_t *blocks, uint32_t *bsize);   /* false: a block size we cannot use */
void usb_inquiry_model(const uint8_t inq[36], char *out, int cap);

/* usb audio: a UAC1/UAC2 playback device, found while a configuration is parsed */
bool usb_audio_attach(usb_hcd_t *h, usb_dev_t *tmpl, const uint8_t *cfg, int len);
void usb_audio_detach(usb_dev_t *d);
void usb_audio_poll(void);                       /* send and reap isochronous packets */
bool usb_audio_present(void);
bool usb_audio_any(void);                 /* a USB audio device was seen, playing or not */
void usb_audio_diag(char *buf, int cap);        /* packets sent, errors, queue depth */
/* The default format (Sound page): the stream is restarted by the USB task in
 * the alternate setting nearest to it. usb_audio_format says what plays now. */
void usb_audio_set_format(int rate, int bits);
bool usb_audio_format(int *rate, int *bits);
bool usb_audio_format_pending(void);            /* a restart is waiting for the USB task */
const char *usb_audio_problem(void);            /* "" or why a USB audio device is not playing */
void usb_audio_retry(void);                     /* try a device that was detected but not started */
void usb_audio_realtek_manual(bool on);         /* Realtek codec "manual mode" tickbox */

/* host controllers */
void uhci_probe(void);
void ohci_probe(void);
void ehci_probe(void);
void xhci_probe(void);

#endif
