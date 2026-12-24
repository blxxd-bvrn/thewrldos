/* xHCI: the USB 3.x host controller interface, and the only USB controller a
 * machine made in the last decade has. Everything moves through rings of TRBs
 * (transfer request blocks) in memory: a command ring for the controller, one
 * transfer ring per endpoint, and an event ring the controller fills in. There
 * are no interrupts here; the rings are polled, like the UHCI driver.
 *
 * Layout follows the xHCI 1.1 specification: registers in BAR0 (MMIO), devices
 * addressed by slot, a device context base address array the controller reads,
 * and contexts that are 32 or 64 bytes depending on HCCPARAMS1.CSZ.
 *
 * Enumeration: reset and enable the port, Enable Slot, Address Device with BSR
 * (which activates endpoint 0 but leaves the address at 0), read the device
 * descriptor, then Address Device again with the address the USB core picked.
 *
 * Interrupt endpoints are asynchronous by nature: an IN TRB stays queued until
 * the device has something to say, so a poll arms a TRB, returns nothing, and
 * collects the completion on a later poll. Bulk and control transfers are
 * awaited directly. */
#ifndef WRLD_NO_USB                    /* both editions; -DWRLD_NO_USB leaves USB out */
#include "usb.h"
#include "devmgr.h"

/* ---------------- register offsets ---------------- */
#define CAPLENGTH   0x00
#define HCSPARAMS1  0x04
#define HCSPARAMS2  0x08
#define HCCPARAMS1  0x10
#define DBOFF       0x14
#define RTSOFF      0x18
/* Operational registers are relative to CAPLENGTH (x->op); the capability
 * registers above are absolute from the BAR. */
#define USBCMD      0x00
#define USBSTS      0x04
#define PAGESIZE    0x08
#define CRCR        0x18
#define DCBAAP      0x30
#define CONFIG      0x38
#define PORTSC(p)   (0x400 + (p) * 0x10)

#define CMD_RUN     (1u << 0)
#define CMD_HCRST   (1u << 1)
#define STS_HCH     (1u << 0)
#define STS_CNR     (1u << 11)

#define PORT_CCS    (1u << 0)
#define PORT_PED    (1u << 1)
#define PORT_PR     (1u << 4)
#define PORT_PP     (1u << 9)
#define PORT_CSC    (1u << 17)
#define PORT_PEC    (1u << 18)
#define PORT_WRC    (1u << 19)
#define PORT_OCC    (1u << 20)
#define PORT_PRC    (1u << 21)
#define PORT_PLC    (1u << 22)
#define PORT_CEC    (1u << 23)
#define PORT_CHANGE (PORT_CSC | PORT_PEC | PORT_WRC | PORT_OCC | PORT_PRC | PORT_PLC | PORT_CEC)

/* TRB types */
#define TRB_NORMAL       1
#define TRB_SETUP        2
#define TRB_DATA         3
#define TRB_STATUS       4
#define TRB_ISOCH        5
#define TRB_LINK         6
#define TRB_ENABLE_SLOT  9
#define TRB_DISABLE_SLOT 10
#define TRB_ADDRESS      11
#define TRB_CONFIGURE    12
#define TRB_RESET_EP     14
#define TRB_STOP_EP      15
#define TRB_SET_DEQ      16
#define TRB_CMD_COMPLETE 33
#define TRB_TRANSFER     32

#define TRB_CYCLE  (1u << 0)
#define TRB_TC     (1u << 1)
#define TRB_ISP    (1u << 2)
#define TRB_IOC    (1u << 5)
#define TRB_IDT    (1u << 6)
#define TRB_DIR    (1u << 16)
#define TRB_BSR    (1u << 9)
#define TRB_SIA    (1u << 31)            /* isochronous: schedule as soon as possible */
#define T(t)       ((uint32_t)(t) << 10)

#define TRB_LEN     0x00FFFFFFu
#define TRB_CODE(s) (((s) >> 24) & 0xFF)
#define TRB_EPC(c)  (((c) >> 16) & 0x1F)

#define CC_SUCCESS 1
#define CC_STALL   6
#define CC_SHORT   13

#define EP_CTL      4
#define EP_ISOCH_OUT 1
#define EP_BULK_OUT 2
#define EP_BULK_IN  6
#define EP_INT_IN   7
#define EP_ISOCH_IN  5

typedef struct { uint64_t param; uint32_t status; uint32_t control; } trb_t;

typedef struct {
    trb_t *trb;
    uint64_t phys;
    int n;                     /* usable entries (the link TRB is one past) */
    int idx, ccs;
} ring_t;

typedef struct xdev {
    int slot, addr, speed, root_port, route;
    int hw_addr;               /* the address the controller assigned (normally the slot) */
    int tt_slot, tt_port;      /* high-speed hub slot and port for a full/low-speed child */
    bool bsr;                  /* endpoint 0 answers, the address is still 0 */
    int ep0_maxpkt;
    ring_t ep0;
    struct {
        ring_t ring;
        int maxpkt, dci;
        bool configured;
        uint64_t armed;        /* an interrupt IN TRB waiting in the controller */
        int armed_len;
        int errors;            /* failed interrupt transfers in a row */
        bool ever_done;        /* the endpoint has completed a transfer */
        int idle;              /* polls since it was armed, while it never has */
        uint8_t *ibuf;         /* this endpoint's own report buffer, one packet long */
    } ep[32];                  /* indexed by DCI: ep*2 + direction (IN=1) */
    int max_dci;
    struct xdev *next;
} xdev_t;

typedef struct {
    usb_hcd_t hcd;
    volatile uint32_t *mmio;
    uint16_t op;               /* operational register base (CAPLENGTH) */
    int max_slots, max_ports;
    int ctx;                   /* bytes per context */
    uint32_t dboff, rtsoff;
    uint64_t *dcbaa;
    ring_t cmd, evt;
    trb_t *erst;
    uint8_t *buf;              /* one page of bounce buffer */
    xdev_t *devs, *pending;
    uint8_t port_speed[32];
    /* events that were popped while looking for someone else's completion */
    uint64_t pendp[256];
    uint32_t pends[256], pendc[256];
    int npend;
} xhci_t;

static uint32_t r32(xhci_t *x, int off) { return x->mmio[off / 4]; }
static void w32(xhci_t *x, int off, uint32_t v) { x->mmio[off / 4] = v; }
static uint64_t r64(xhci_t *x, int off) { return (uint64_t)r32(x, off) | ((uint64_t)r32(x, off + 4) << 32); }
static void w64(xhci_t *x, int off, uint64_t v) { w32(x, off, (uint32_t)v); w32(x, off + 4, (uint32_t)(v >> 32)); }
static void ring_doorbell(xhci_t *x, int slot, int target) {
    __asm__ volatile("" ::: "memory");                      /* TRB/context writes visible before the doorbell */
    w32(x, x->dboff + slot * 4, (uint32_t)target);
}
static void uwait(uint32_t ms) { uint32_t t0 = timer_ticks(); while ((int32_t)(timer_ticks() - t0) < (int32_t)ms) task_sleep(1); }
/* A hardware wait polls for a tiny slice (about a fraction of a millisecond)
 * and then sleeps whole timer ticks. timer_ticks() only advances every 4 ms,
 * so using it for a "2 ms" spin actually kept task_yield() hot for a full
 * tick on every wait, even for transfers that were going to time out. */
#define WAIT_SPIN_CYCLES 1000000ull
static void wait_step(void) { task_sleep(1); }
static void wait_spin(uint64_t *spin_end) {
    if (rdtsc() < *spin_end) __asm__ volatile("pause" ::: "memory");
    else task_sleep(1);
}

/* ---------------- rings ---------------- */
static void ring_init(ring_t *r, int entries, bool linked)
{
    r->trb = kmalloc_aligned((size_t)entries * sizeof(trb_t), 64);
    r->phys = (uint64_t)(uintptr_t)r->trb;
    if (!r->trb) { r->n = 0; return; }
    memset(r->trb, 0, (size_t)entries * sizeof(trb_t));
    r->n = linked ? entries - 1 : entries;
    r->idx = 0; r->ccs = 1;
    if (linked) {
        trb_t *l = &r->trb[r->n];
        l->param = r->phys;
        l->status = 0;
        l->control = T(TRB_LINK) | TRB_TC | TRB_CYCLE;
    }
}

static uint64_t ring_push(ring_t *r, uint64_t param, uint32_t status, uint32_t type, uint32_t flags)
{
    if (!r->n) return 0;
    if (r->idx >= r->n) {                                     /* follow the link */
        trb_t *l = &r->trb[r->n];
        l->control = (l->control & ~TRB_CYCLE) | (uint32_t)r->ccs;
        r->idx = 0;
        r->ccs ^= 1;
    }
    trb_t *t = &r->trb[r->idx];
    t->param = param;
    t->status = status;
    t->control = T(type) | flags | (uint32_t)r->ccs;
    uint64_t addr = r->phys + (uint64_t)r->idx * sizeof(trb_t);
    r->idx++;
    return addr;
}

/* the dequeue pointer for a context: address plus the current cycle state */
static uint64_t ring_dequeue(ring_t *r) { return (r->phys + (uint64_t)r->idx * sizeof(trb_t)) | (uint64_t)(r->ccs & 1); }

static bool evt_pop(xhci_t *x, uint64_t *param, uint32_t *status, uint32_t *control)
{
    ring_t *r = &x->evt;
    volatile trb_t *v = (volatile trb_t *)&r->trb[r->idx];
    uint32_t c = v->control;
    if ((c & TRB_CYCLE) != (uint32_t)r->ccs) return false;
    *param = v->param;
    *status = v->status;
    *control = c;
    r->idx++;
    if (r->idx >= r->n) { r->idx = 0; r->ccs ^= 1; }
    __asm__ volatile("" ::: "memory");
    w64(x, x->rtsoff + 0x38, (r->phys + (uint64_t)r->idx * sizeof(trb_t)) | 8);   /* ERDP + EHB */
    return true;
}

/* Completions for other endpoints are kept here until their owner asks; the
 * event ring is shared by every device on the controller. */
static void pend_drop(xhci_t *x, int i)
{
    int n = x->npend - i - 1;
    if (n > 0) {
        memmove(&x->pendp[i], &x->pendp[i + 1], (size_t)n * sizeof x->pendp[0]);
        memmove(&x->pends[i], &x->pends[i + 1], (size_t)n * sizeof x->pends[0]);
        memmove(&x->pendc[i], &x->pendc[i + 1], (size_t)n * sizeof x->pendc[0]);
    }
    x->npend--;
}
static void pend_put(xhci_t *x, uint64_t p, uint32_t s, uint32_t c)
{
    if (x->npend >= 256) pend_drop(x, 0);                     /* the oldest is the least likely to be wanted */
    x->pendp[x->npend] = p; x->pends[x->npend] = s; x->pendc[x->npend] = c;
    x->npend++;
}
/* forget what is stashed for an endpoint that is being restarted */
static void pend_purge(xhci_t *x, int slot, int dci)
{
    for (int i = x->npend - 1; i >= 0; i--)
        if (((x->pendc[i] >> 10) & 0x3F) == TRB_TRANSFER &&
            (int)((x->pendc[i] >> 24) & 0xFF) == slot && (int)TRB_EPC(x->pendc[i]) == dci)
            pend_drop(x, i);
}
/* a stashed transfer event for either TRB that ended in an error */
static bool pend_take_error(xhci_t *x, uint64_t a, uint64_t b, uint32_t *code)
{
    for (int i = 0; i < x->npend; i++) {
        if (((x->pendc[i] >> 10) & 0x3F) != TRB_TRANSFER) continue;
        if (!x->pendp[i] || (x->pendp[i] != a && x->pendp[i] != b)) continue;
        uint32_t cc = TRB_CODE(x->pends[i]);
        if (cc == CC_SUCCESS || cc == CC_SHORT) continue;
        *code = cc;
        pend_drop(x, i);
        return true;
    }
    return false;
}
static bool pend_take(xhci_t *x, uint32_t type, uint64_t match, uint32_t *status, uint32_t *control)
{
    for (int i = 0; i < x->npend; i++) {
        if (((x->pendc[i] >> 10) & 0x3F) == type && (match == 0 || x->pendp[i] == match)) {
            *status = x->pends[i];
            *control = x->pendc[i];
            pend_drop(x, i);
            return true;
        }
    }
    return false;
}
/* Non-blocking: look in the stash, then drain what the controller wrote. */
static bool take_event(xhci_t *x, uint32_t type, uint64_t match, uint32_t *status, uint32_t *control)
{
    if (pend_take(x, type, match, status, control)) return true;
    uint64_t param; uint32_t s, c;
    /* Never drain more than one full ring per call: a controller that keeps
     * producing events cannot trap the caller in this loop. Leftover events
     * stay in the ring for the next poll. */
    int guard = x->evt.n > 0 ? x->evt.n : 256;
    while (guard-- > 0 && evt_pop(x, &param, &s, &c)) {
        uint32_t t = (c >> 10) & 0x3F;
        if (t == type && (match == 0 || param == match)) {
            *status = s;
            *control = c;
            return true;
        }
        /* Only a completion has someone waiting for it. Port changes and
         * controller notices would otherwise sit in the stash until it is
         * full, and the next report that needed stashing would be lost. */
        if (t == TRB_TRANSFER || t == TRB_CMD_COMPLETE) pend_put(x, param, s, c);
    }
    return false;
}

static bool evt_wait(xhci_t *x, uint32_t type, uint64_t match, int timeout_ms,
                     uint32_t *code, int *slot, uint32_t *left)
{
    uint32_t t0 = timer_ticks();
    uint64_t spin_end = rdtsc() + WAIT_SPIN_CYCLES;
    for (;;) {
        uint32_t status, control;
        if (take_event(x, type, match, &status, &control)) {
            if (code) *code = TRB_CODE(status);
            if (slot) *slot = (control >> 24) & 0xFF;
            if (left) *left = status & TRB_LEN;
            return true;
        }
        if ((int32_t)(timer_ticks() - t0) >= timeout_ms) return false;
        /* Poll briefly for an answer that is already in flight, then sleep
         * whole ticks so a stalled controller or device does not spin the CPU. */
        wait_spin(&spin_end);
    }
}

/* ---------------- contexts ---------------- */
/* One context is 32 or 64 bytes; a device context holds a slot and 31 endpoint
 * contexts, an input context the same plus the input control context. */
static uint32_t *ctx_alloc(xhci_t *x, int contexts)
{
    uint32_t *p = kmalloc_aligned((size_t)contexts * x->ctx, 64);
    if (p) memset(p, 0, (size_t)contexts * x->ctx);
    return p;
}
static int ctx_dwords(xhci_t *x) { return x->ctx / 4; }
static uint32_t *ictx_slot(xhci_t *x, uint32_t *in) { return in + ctx_dwords(x); }
static uint32_t *ictx_ep(xhci_t *x, uint32_t *in, int dci) { return in + ctx_dwords(x) * (1 + dci); }

static void fill_slot(xhci_t *x, uint32_t *s, xdev_t *d, int entries, int addr)
{
    (void)x;
    s[0] = (uint32_t)(d->route & 0xFFFFF) | ((uint32_t)d->speed << 20) | ((uint32_t)entries << 27);
    s[1] = (uint32_t)d->root_port << 16;
    if (d->tt_slot && (d->speed == 1 || d->speed == 2))
        s[2] = (uint32_t)(d->tt_slot & 0xFF) | ((uint32_t)d->tt_port << 8);
    s[3] = (uint32_t)addr;
}
/* `dequeue` is a ring pointer with the DCS bit in bit 0 */
/* `esit` is the most a periodic endpoint moves per service interval; the
 * controller reserves bus time from it, and schedules nothing for zero. */
static void fill_ep(xhci_t *x, uint32_t *e, int type, uint64_t dequeue, int maxpkt, int interval, int esit,
                    int cerr)
{
    (void)x;
    e[0] = (uint32_t)(interval & 0xFF) << 16;
    e[1] = (uint32_t)type << 3 | ((uint32_t)cerr << 1) | ((uint32_t)maxpkt << 16);
    e[2] = (uint32_t)(dequeue & 0xFFFFFFF0ull) | (uint32_t)(dequeue & 1);
    e[3] = (uint32_t)(dequeue >> 32);
    e[4] = (uint32_t)(esit ? esit : 8) | ((uint32_t)esit << 16);     /* average TRB length, max ESIT payload */
}

static int xhci_cmd(xhci_t *x, int slot, uint64_t param, uint32_t status, uint32_t type,
                    uint32_t flags, uint32_t *code_out, int *slot_out)
{
    uint64_t addr = ring_push(&x->cmd, param, status, type, flags | ((uint32_t)slot << 24));
    if (!addr) return -1;
    ring_doorbell(x, 0, 0);
    uint32_t code = 0; int got_slot = 0;
    if (!evt_wait(x, TRB_CMD_COMPLETE, addr, 5000, &code, &got_slot, NULL)) {
        klog("xhci: command %u timed out", type);
        usb_diag("xHCI cmd %u to sts %x", type, r32(x, x->op + USBSTS));
        return -1;
    }
    if (code_out) *code_out = code;
    if (slot_out) *slot_out = got_slot;
    return code == CC_SUCCESS ? 0 : -1;
}

static int xhci_address(xhci_t *x, xdev_t *d, int addr, bool bsr, int maxpkt)
{
    uint32_t *in = ctx_alloc(x, 32);
    if (!in) return -1;
    in[1] = 0x3;                                             /* add slot and EP0 */
    fill_slot(x, ictx_slot(x, in), d, 1, 0);                 /* the controller assigns the address */
    fill_ep(x, ictx_ep(x, in, 1), EP_CTL, ring_dequeue(&d->ep0), maxpkt, 0, 0, 3);
    uint32_t code = 0;
    int r = xhci_cmd(x, d->slot, (uint64_t)(uintptr_t)in, 0, TRB_ADDRESS, bsr ? TRB_BSR : 0, &code, NULL);
    kfree_aligned(in);
    if (r < 0) { klog("xhci: address device failed (code %u, slot %d)", code, d->slot); usb_diag("xHCI addr sp %d mp %d", d->speed, maxpkt); return -1; }
    {   /* the device address the controller wrote into the output slot context */
        uint32_t *out = (uint32_t *)(uintptr_t)x->dcbaa[d->slot];
        if (out) {
            int ha = (int)(out[3] & 0xFF);
            if (ha) d->hw_addr = ha;
        }
    }
    (void)addr;
    return 0;
}

static int xhci_configure(xhci_t *x, xdev_t *d, int epnum, bool in, int maxpkt, int eptype)
{
    int dci = epnum * 2 + (in ? 1 : 0);
    /* A previous configure attempt may have failed after allocating the ring;
     * do not leak one aligned ring on every poll retry. */
    if (d->ep[dci].ring.trb) {
        kfree_aligned(d->ep[dci].ring.trb);
        d->ep[dci].ring.trb = NULL;
        d->ep[dci].ring.n = 0;
    }
    ring_init(&d->ep[dci].ring, 32, true);
    if (!d->ep[dci].ring.n) return -1;
    /* the input control context, the slot context, and one per endpoint up to
     * this one: endpoint 15 uses context 32 */
    uint32_t *inctx = ctx_alloc(x, dci + 2);
    if (!inctx) return -1;
    inctx[1] = 0x1 | (1u << dci);
    int entries = d->max_dci > dci ? d->max_dci : dci;
    fill_slot(x, ictx_slot(x, inctx), d, entries, d->hw_addr ? d->hw_addr : d->slot);
    fill_ep(x, ictx_ep(x, inctx, dci), eptype, ring_dequeue(&d->ep[dci].ring), maxpkt, 6,
            eptype == EP_INT_IN || eptype == EP_ISOCH_OUT ? maxpkt : 0,
            eptype == EP_ISOCH_OUT ? 0 : 3);
    uint32_t code = 0;
    int r = xhci_cmd(x, d->slot, (uint64_t)(uintptr_t)inctx, 0, TRB_CONFIGURE, 0, &code, NULL);
    kfree_aligned(inctx);
    if (r < 0) {
        klog("xhci: configure endpoint %d failed (code %u)", epnum, code);
        usb_diag("xHCI cfg ep %d code %u", epnum, code);
        kfree_aligned(d->ep[dci].ring.trb);
        d->ep[dci].ring.trb = NULL;
        d->ep[dci].ring.n = 0;
        return -1;
    }
    d->max_dci = entries;
    if (!d->ep[dci].ibuf) {
        int sz = maxpkt > 0 ? maxpkt : 8;
        if (sz > 4096) sz = 4096;
        d->ep[dci].ibuf = kmalloc((size_t)sz);
        if (!d->ep[dci].ibuf) return -1;
    }
    d->ep[dci].configured = true;
    d->ep[dci].maxpkt = maxpkt;
    d->ep[dci].dci = dci;
    return 0;
}

/* ---------------- isochronous playback ---------------- */
static xdev_t *dev_by_addr(xhci_t *x, int addr);
/* An isochronous OUT endpoint is opened once, and then a stream of packets is
 * kept queued: one packet is one service interval of audio (1 ms on a
 * full-speed bus, 125 us on a high-speed one), and the controller plays them
 * in order. SIA lets it start the stream as soon as it can, and every packet
 * after that follows in the next interval. The packets are the caller's
 * buffers; they stay valid until their transfer event comes back. */
static int xhci_iso_open(usb_hcd_t *h, int addr, int ep, int maxpkt, int interval_exp, int esit)
{
    xhci_t *x = h->priv;
    xdev_t *d = dev_by_addr(x, addr);
    if (!d || !ep || ep > 15) return -1;
    if (esit <= 0) esit = maxpkt;
    int dci = ep * 2;                                    /* OUT */
    /* Max ESIT payload is per service interval. On a high-speed or faster bus
     * the interval can span several microframes, each up to maxpkt bytes. */
    int cap = maxpkt;
    if (d->speed >= 3) {
        int exp = interval_exp > 4 ? 4 : interval_exp;
        cap = maxpkt << exp;
    }
    if (esit > cap) esit = cap;
    /* Opened again (a new alternate setting or format): drop the endpoint and
     * add it back in the same command, with a fresh ring, as Linux does when an
     * interface changes its alternate setting. */
    bool again = d->ep[dci].configured && d->ep[dci].dci == dci;
    if (again) {
        /* stop it first, so the controller lets go of the old ring before the drop */
        xhci_cmd(x, d->slot, 0, 0, TRB_STOP_EP, (uint32_t)dci << 16, NULL, NULL);
        pend_purge(x, d->slot, dci);
        if (d->ep[dci].ring.trb) kfree_aligned(d->ep[dci].ring.trb);
        d->ep[dci].ring.trb = NULL;
        d->ep[dci].configured = false;
    }
    ring_init(&d->ep[dci].ring, 128, true);
    if (!d->ep[dci].ring.n) return -1;
    uint32_t *inctx = ctx_alloc(x, dci + 2);
    if (!inctx) return -1;
    if (again) inctx[0] = 1u << dci;                     /* drop flags */
    inctx[1] = 0x1 | (1u << dci);
    int entries = d->max_dci > dci ? d->max_dci : dci;
    fill_slot(x, ictx_slot(x, inctx), d, entries, d->hw_addr ? d->hw_addr : d->slot);
    fill_ep(x, ictx_ep(x, inctx, dci), EP_ISOCH_OUT, ring_dequeue(&d->ep[dci].ring), maxpkt,
            interval_exp, esit, 0);
    uint32_t code = 0;
    int r = xhci_cmd(x, d->slot, (uint64_t)(uintptr_t)inctx, 0, TRB_CONFIGURE, 0, &code, NULL);
    kfree_aligned(inctx);
    if (r < 0) {
        klog("xhci: configure isochronous endpoint %d failed (code %u)", ep, code);
        usb_diag("xHCI iso ep %d code %u", ep, code);
        return -1;
    }
    d->max_dci = entries;
    d->ep[dci].configured = true;
    d->ep[dci].maxpkt = maxpkt;
    d->ep[dci].dci = dci;
    d->ep[dci].armed = 0;
    return 0;
}

static uint64_t xhci_iso_send(usb_hcd_t *h, int addr, int ep, const void *buf, int len)
{
    xhci_t *x = h->priv;
    xdev_t *d = dev_by_addr(x, addr);
    int dci = ep * 2;
    if (!d || !ep || ep > 15 || !d->ep[dci].configured) return 0;
    uint64_t trb = ring_push(&d->ep[dci].ring, (uint64_t)(uintptr_t)buf, (uint32_t)len,
                             TRB_ISOCH, TRB_IOC | TRB_SIA);
    if (!trb) return 0;
    ring_doorbell(x, d->slot, ep * 2);
    return trb;
}

static int xhci_iso_done(usb_hcd_t *h, int addr, int ep, uint64_t trb)
{
    xhci_t *x = h->priv;
    xdev_t *d = dev_by_addr(x, addr);
    if (!d) return 1;
    uint32_t status, control;
    if (!take_event(x, TRB_TRANSFER, trb, &status, &control)) return 0;
    uint32_t code = TRB_CODE(status);
    if (code != CC_SUCCESS && code != CC_SHORT) return -(int)(code ? code : 1);
    return 1;
}

/* ---------------- transfers ---------------- */
static xdev_t *dev_by_addr(xhci_t *x, int addr)
{
    if (addr == 0) return x->pending;
    for (xdev_t *d = x->devs; d; d = d->next) if (!d->bsr && d->addr == addr) return d;
    return NULL;
}

/* A hub's slot context must say that it is a hub, how many ports it has, and,
 * for a high-speed hub, its TT think time. The controller uses the hub's slot
 * when it routes a transfer downstream, so a device behind the hub cannot be
 * reached until this has been programmed. */
static void xhci_hub_info(usb_hcd_t *h, int addr, int ports, int think_time)
{
    xhci_t *x = h->priv;
    xdev_t *d = dev_by_addr(x, addr);
    if (!d) return;
    uint32_t *out = (uint32_t *)(uintptr_t)x->dcbaa[d->slot];
    if (!out) return;
    if (ports < 1) ports = 1;
    if (ports > 255) ports = 255;
    uint32_t *in = ctx_alloc(x, 32);
    if (!in) return;
    in[1] = 0x1;                                            /* update the slot context */
    uint32_t *s = ictx_slot(x, in);
    memcpy(s, out, (size_t)x->ctx);
    s[0] |= 1u << 26;                                       /* Hub */
    if (d->speed != 3) s[0] &= ~(1u << 25);                 /* MTT only on a high-speed hub */
    s[1] = (s[1] & 0x00FFFFFFu) | ((uint32_t)ports << 24);  /* Number of Ports */
    if (d->speed == 3) s[2] = (s[2] & ~0x000F0000u) | ((uint32_t)(think_time & 3) << 16);
    uint32_t code = 0;
    int r = xhci_cmd(x, d->slot, (uint64_t)(uintptr_t)in, 0, TRB_CONFIGURE, 0, &code, NULL);
    kfree_aligned(in);
    if (r < 0) {
        klog("xhci: hub %d slot update failed (code %u)", addr, code);
        usb_diag("xHCI hub %d code %u", addr, code);
    }
}

static int xhci_run_trb(xhci_t *x, xdev_t *d, int epnum, int dci, uint64_t param, uint32_t status,
                        bool in, int timeout_ms, uint32_t *left)
{
    (void)in;                                                /* a Normal TRB has no direction bit: the endpoint has it */
    uint64_t addr = ring_push(&d->ep[dci].ring, param, status, TRB_NORMAL, TRB_IOC);
    if (!addr) return -1;
    ring_doorbell(x, d->slot, dci);
    uint32_t code = 0;
    if (!evt_wait(x, TRB_TRANSFER, addr, timeout_ms, &code, NULL, left)) return -2;
    if (code != CC_SUCCESS && code != CC_SHORT) {
        klog("xhci: transfer on slot %d dci %d failed (code %u)", d->slot, dci, code);
        return -1;
    }
    return 0;
}

/* An error leaves an endpoint halted, and a transfer that timed out is still
 * queued on it. Either way nothing moves on it again until it is reset (or
 * stopped) and told where its ring carries on. */
static void xhci_ep_restart(xhci_t *x, xdev_t *d, int dci, ring_t *r, bool halted)
{
    xhci_cmd(x, d->slot, 0, 0, halted ? TRB_RESET_EP : TRB_STOP_EP, (uint32_t)dci << 16, NULL, NULL);
    pend_purge(x, d->slot, dci);
    xhci_cmd(x, d->slot, ring_dequeue(r), 0, TRB_SET_DEQ, (uint32_t)dci << 16, NULL, NULL);
}

static int xhci_control(usb_hcd_t *h, int addr, bool low, uint8_t type, uint8_t req,
                        uint16_t value, uint16_t index, void *buf, int len)
{
    (void)low;
    xhci_t *x = h->priv;
    xdev_t *d = dev_by_addr(x, addr);
    if (!d) return -1;

    if (type == 0x00 && req == 5) {                          /* SET_ADDRESS: the slot does it */
        int ep0 = d->ep0_maxpkt;
        if (!ep0) ep0 = d->speed >= 4 ? 512 : d->speed == 2 ? 8 : 64;
        if (xhci_address(x, d, (int)value, false, ep0) < 0) return -1;
        d->addr = (int)value;
        d->bsr = false;
        if (x->pending == d) x->pending = NULL;
        d->next = x->devs; x->devs = d;
        return 0;
    }

    if (len > 4096) return -1;
    uint8_t *setup = x->buf;
    setup[0] = type; setup[1] = req;
    setup[2] = (uint8_t)value; setup[3] = (uint8_t)(value >> 8);
    setup[4] = (uint8_t)index; setup[5] = (uint8_t)(index >> 8);
    setup[6] = (uint8_t)len;   setup[7] = (uint8_t)(len >> 8);
    bool in = (type & 0x80) != 0;
    uint8_t *data = x->buf + 64;
    if (len) { if (in) memset(data, 0, (size_t)len); else memcpy(data, buf, len); }

    /* the setup stage says whether a data stage follows, and which way it runs */
    uint32_t trt = len ? (in ? 3u : 2u) << 16 : 0;
    uint64_t setup_val; memcpy(&setup_val, setup, 8);
    uint64_t first = ring_push(&d->ep0, setup_val, 8, TRB_SETUP, TRB_IDT | trt);
    if (!first) return -1;
    /* an IN data stage reports for itself, so a short answer gives its real length */
    uint64_t mid = 0;
    if (len) {
        mid = ring_push(&d->ep0, (uint64_t)(uintptr_t)data, (uint32_t)len, TRB_DATA,
                        in ? TRB_DIR | TRB_ISP | TRB_IOC : 0);
        if (!mid) return -1;
    }
    /* the status stage runs the other way from the data stage, and interrupts */
    uint64_t last = ring_push(&d->ep0, 0, 0, TRB_STATUS, TRB_IOC | (in && len ? 0 : TRB_DIR));
    if (!last) return -1;
    ring_doorbell(x, d->slot, 1);

    uint32_t code = 0, left = 0, s, c;
    bool done = false;
    uint32_t t0 = timer_ticks();
    uint64_t spin_end = rdtsc() + WAIT_SPIN_CYCLES;
    int wait_ms = h->ctl_timeout > 0 ? h->ctl_timeout : 2000;
    while ((int32_t)(timer_ticks() - t0) < wait_ms) {
        if (take_event(x, TRB_TRANSFER, last, &s, &c)) { code = TRB_CODE(s); done = true; break; }
        /* an error ends the transfer at the stage it happened in */
        if (pend_take_error(x, first, mid, &code)) { done = true; break; }
        wait_spin(&spin_end);
    }
    if (!done || (code != CC_SUCCESS && code != CC_SHORT)) {
        if (done) {
            klog("xhci: control %02x/%02x value %04x index %04x on slot %d failed (code %u)", type, req, value, index, d->slot, code);
            usb_diag("xHCI ctl %02x/%02x v%04x dev %d%s code %u", type, req, value, d->addr, d->tt_port ? " hub" : "", code);
        } else {
            klog("xhci: control %02x/%02x value %04x index %04x on slot %d timed out", type, req, value, index, d->slot);
            usb_diag("xHCI ctl %02x/%02x v%04x dev %d%s timeout", type, req, value, d->addr, d->tt_port ? " hub" : "");
        }
        xhci_ep_restart(x, d, 1, &d->ep0, done);
        return -1;
    }
    if (mid && in && pend_take(x, TRB_TRANSFER, mid, &s, &c)) left = s & TRB_LEN;
    int got = len - (int)left;
    if (got < 0) got = 0;
    if (in && len) memcpy(buf, data, got);
    if (in && req == 6 && value == 0x0100 && got >= 8) {
        uint8_t m = ((const uint8_t *)buf)[7];
        /* SuperSpeed descriptors give an exponent (9 = 512); USB 2 gives bytes */
        d->ep0_maxpkt = d->speed >= 4 ? (m >= 1 && m <= 12 ? 1 << m : 512) : m;
    }
    return in ? got : len;
}

/* An interrupt IN stays queued in the controller until the device answers, so
 * arm it once and collect the completion on a later poll. */
static int xhci_poll_in(xhci_t *x, xdev_t *d, int epnum, void *buf, int len)
{
    int dci = epnum * 2 + 1;
    if (!d->ep[dci].ibuf || d->ep[dci].errors >= 8) return -1;
    uint32_t status, control;
    if (d->ep[dci].armed && take_event(x, TRB_TRANSFER, d->ep[dci].armed, &status, &control)) {
        uint32_t code = TRB_CODE(status);
        int got = d->ep[dci].armed_len - (int)(status & TRB_LEN);
        d->ep[dci].armed = 0;
        if (code != CC_SUCCESS && code != CC_SHORT) {
            if (!d->ep[dci].errors++) {
                klog("xhci: interrupt endpoint %d on slot %d failed (code %u)", epnum, d->slot, code);
                usb_diag("xHCI int dev %d ep %d code %u", d->addr, epnum, code);
            }
            xhci_ep_restart(x, d, dci, &d->ep[dci].ring, true);
            if (code == CC_STALL) {                          /* CLEAR_FEATURE(ENDPOINT_HALT) */
                int saved_to = x->hcd.ctl_timeout;
                x->hcd.ctl_timeout = 100;                    /* never stall HID polling for 2 s */
                xhci_control(&x->hcd, d->addr, false, 0x02, 1, 0, (uint16_t)(0x80 | epnum), NULL, 0);
                x->hcd.ctl_timeout = saved_to;
            }
            return -1;
        }
        d->ep[dci].errors = 0;
        d->ep[dci].ever_done = true;
        d->ep[dci].idle = 0;
        if (got < 0) got = 0;
        if (got > len) got = len;
        if (got) memcpy(buf, d->ep[dci].ibuf, got);
        /* Keep one interrupt IN queued while we return this report, so the next
         * poll can collect another instead of spending a whole poll re-arming. */
        int room = d->ep[dci].maxpkt;
        uint64_t trb = ring_push(&d->ep[dci].ring, (uint64_t)(uintptr_t)d->ep[dci].ibuf, (uint32_t)room,
                                 TRB_NORMAL, TRB_IOC);
        if (trb) {
            ring_doorbell(x, d->slot, dci);
            d->ep[dci].armed = trb;
            d->ep[dci].armed_len = room;
        }
        return got;
    }
    if (!d->ep[dci].armed) {
        /* Always a whole packet: a buffer shorter than what the device sends is
         * a babble error, and that halts the endpoint. */
        int room = d->ep[dci].maxpkt;
        uint64_t trb = ring_push(&d->ep[dci].ring, (uint64_t)(uintptr_t)d->ep[dci].ibuf, (uint32_t)room,
                                 TRB_NORMAL, TRB_IOC);
        if (!trb) return -1;
        ring_doorbell(x, d->slot, dci);
        d->ep[dci].armed = trb;
        d->ep[dci].armed_len = room;
        d->ep[dci].idle = 0;
    } else if (!d->ep[dci].ever_done && ++d->ep[dci].idle > 1000) {
        /* Armed for eight seconds and never completed once: the controller is
         * not polling this endpoint (or the doorbell was missed). Restart it;
         * the next poll arms it again. */
        d->ep[dci].idle = 0;
        d->ep[dci].armed = 0;
        xhci_ep_restart(x, d, dci, &d->ep[dci].ring, false);
    }
    return -2;
}

static int xhci_transfer(usb_hcd_t *h, int addr, bool low, int ep, bool in,
                         uint16_t maxpkt, uint8_t *toggle, void *buf, int len, int timeout_ms)
{
    (void)low; (void)toggle;
    xhci_t *x = h->priv;
    xdev_t *d = dev_by_addr(x, addr);
    if (!d || !ep || ep > 15) return -1;
    if (len > 4096) len = 4096;
    bool poll = timeout_ms <= 100;
    int dci = ep * 2 + (in ? 1 : 0);
    if (!d->ep[dci].configured) {
        int eptype = poll ? EP_INT_IN : (in ? EP_BULK_IN : EP_BULK_OUT);
        if (xhci_configure(x, d, ep, in, maxpkt, eptype) < 0) return -1;
    }
    if (poll && in) return xhci_poll_in(x, d, ep, buf, len);
    if (!in) memcpy(x->buf, buf, len);
    uint32_t left = 0;
    int r = xhci_run_trb(x, d, ep, dci, (uint64_t)(uintptr_t)x->buf,
                         (uint32_t)len, in, timeout_ms, &left);
    if (r == -2) return -2;
    if (r < 0) return -1;
    int got = len - (int)left;
    if (got < 0) got = 0;
    if (in && got) memcpy(buf, x->buf, got);
    return got;
}

/* ---------------- ports ---------------- */
static bool xhci_port_reset(usb_hcd_t *h, int port, bool *low_speed)
{
    xhci_t *x = h->priv;
    if (port < 0 || port >= x->max_ports) return false;
    uint32_t v = r32(x, x->op + PORTSC(port));
    if (!(v & PORT_CCS)) return false;
    if (!(v & PORT_PP)) {
        /* PED is write-one-to-clear: never write a set PED back */
        w32(x, x->op + PORTSC(port), (v & ~(PORT_PED | PORT_CHANGE)) | PORT_PP);
        uwait(100);
        v = r32(x, x->op + PORTSC(port));
    }
    w32(x, x->op + PORTSC(port), (v & ~(PORT_PED | PORT_CHANGE)) | PORT_PR);
    uint32_t t0 = timer_ticks();
    while (!(r32(x, x->op + PORTSC(port)) & PORT_PRC) && (int32_t)(timer_ticks() - t0) < 200) wait_step();
    v = r32(x, x->op + PORTSC(port));
    if (!(v & PORT_PRC)) { klog("xhci: port %d reset did not finish", port + 1); usb_diag("xHCI p%d no PRC", port + 1); return false; }
    w32(x, x->op + PORTSC(port), v & ~(PORT_PED | PORT_PR)); /* clear change bits, PED and reset */
    v = r32(x, x->op + PORTSC(port));
    if (!(v & PORT_CCS)) return false;
    t0 = timer_ticks();
    while (!(v & PORT_PED) && (int32_t)(timer_ticks() - t0) < 100) { wait_step(); v = r32(x, x->op + PORTSC(port)); }
    if (!(v & PORT_PED)) { klog("xhci: port %d did not enable", port + 1); usb_diag("xHCI p%d no PED", port + 1); return false; }
    x->port_speed[port] = (uint8_t)((v >> 10) & 0xF);
    w32(x, x->op + PORTSC(port), v & ~(PORT_PED | PORT_PR)); /* clear CSC/PEC/PRC */
    *low_speed = x->port_speed[port] == 2;
    return true;
}

/* Is something still on this root port? Reading PORTSC has no side effects. */
static bool xhci_port_up(usb_hcd_t *h, int port)
{
    xhci_t *x = h->priv;
    if (port < 0 || port >= x->max_ports) return false;
    return (r32(x, x->op + PORTSC(port)) & PORT_CCS) != 0;
}

/* The speed the port negotiated at reset (xHCI speed code: 1 full, 2 low, 3 high,
 * 4 SuperSpeed). The core needs it to time an isochronous stream correctly. */
static int xhci_port_speed(usb_hcd_t *h, int port)
{
    xhci_t *x = h->priv;
    if (port < 0 || port >= x->max_ports) return 0;
    return x->port_speed[port];
}

/* Give a slot back: stop it, forget its events, and free its device context. */
static void xhci_slot_free(xhci_t *x, int slot)
{
    xhci_cmd(x, slot, 0, 0, TRB_DISABLE_SLOT, 0, NULL, NULL);
    for (int dci = 0; dci < 32; dci++) pend_purge(x, slot, dci);
    if (slot > 0 && slot <= x->max_slots && x->dcbaa[slot]) {
        kfree_aligned((void *)(uintptr_t)x->dcbaa[slot]);
        x->dcbaa[slot] = 0;
    }
}

/* The core let go of a device: stop its slot and give every ring back, so the
 * slot number and the memory can be used by the device plugged in next. */
static void xhci_del_device(usb_hcd_t *h, int addr)
{
    xhci_t *x = h->priv;
    xdev_t *d;
    if (addr == 0) {                                          /* still being enumerated */
        d = x->pending;
        if (!d) return;
        x->pending = NULL;
    } else {
        xdev_t **pp = &x->devs;
        while (*pp && (*pp)->addr != addr) pp = &(*pp)->next;
        d = *pp;
        if (!d) return;
        *pp = d->next;
    }
    xhci_slot_free(x, d->slot);
    for (int i = 0; i < 32; i++) {
        if (d->ep[i].ring.trb) kfree_aligned(d->ep[i].ring.trb);
        kfree(d->ep[i].ibuf);
    }
    if (d->ep0.trb) kfree_aligned(d->ep0.trb);
    kfree(d);
}

/* The core found a device: give it a slot, and let endpoint 0 answer at address 0. */
static bool xhci_new_device(usb_hcd_t *h, int root_port, int route, bool low,
                            int hub_addr, int hub_port, int speed)
{
    xhci_t *x = h->priv;
    if (root_port < 1 || root_port > x->max_ports) return false;
    uint32_t code = 0; int slot = 0;
    if (xhci_cmd(x, 0, 0, 0, TRB_ENABLE_SLOT, 0, &code, &slot) < 0 || !slot) {
        klog("xhci: no free slot (code %u)", code);
        return false;
    }
    uint32_t *devctx = ctx_alloc(x, 32);
    if (!devctx) { xhci_slot_free(x, slot); return false; }
    x->dcbaa[slot] = (uint64_t)(uintptr_t)devctx;
    xdev_t *d = kzalloc(sizeof *d);
    if (!d) { xhci_slot_free(x, slot); return false; }
    d->slot = slot;
    d->hw_addr = slot;                                        /* the controller usually assigns the slot ID */
    d->root_port = root_port;
    d->route = route;
    xdev_t *hub = hub_addr ? dev_by_addr(x, hub_addr) : NULL;
    /* A SuperSpeed hub also contains the high-speed TT used by USB 2 children.
     * Skipping it made control enumeration work while interrupt-IN reports from
     * full/low-speed mice behind that hub were routed without a translator. */
    d->tt_slot = (hub && hub->speed >= 3) ? hub->slot : 0;
    d->tt_port = hub_port;
    d->speed = speed ? speed : (route ? (low ? 2 : 1)
              : (x->port_speed[root_port - 1] ? x->port_speed[root_port - 1] : 1));
    ring_init(&d->ep0, 32, true);
    if (!d->ep0.n) { kfree(d); xhci_slot_free(x, slot); return false; }
    x->pending = d;
    int ep0 = d->speed >= 4 ? 512 : d->speed == 2 ? 8 : 64;
    if (xhci_address(x, d, 0, true, ep0) < 0) {
        klog("xhci: slot %d could not be addressed", slot);
        usb_diag("xHCI slot %d address failed", slot);
        x->pending = NULL;
        if (d->ep0.trb) kfree_aligned(d->ep0.trb);
        kfree(d);
        xhci_slot_free(x, slot);
        return false;
    }
    d->bsr = true;
    return true;
}

/* ---------------- controller ---------------- */
/* The firmware may still own the USB legacy support capability (and its SMI
 * handlers). Take it over before resetting the controller. */
static void xhci_handoff(xhci_t *x, uint32_t hcc1)
{
    uint32_t off = ((hcc1 >> 16) & 0xFFFF) * 4;
    for (int guard = 0; off && guard < 64; guard++) {
        uint32_t cap = r32(x, off);
        if ((cap & 0xFF) == 1) {                          /* USB Legacy Support */
            if (cap & (1u << 16)) {
                /* HC OS Owned is bit 24 (bit 17 is reserved). */
                w32(x, off, (cap & ~(1u << 16)) | (1u << 24));
                uint32_t t0 = timer_ticks();
                while ((r32(x, off) & (1u << 16)) && (int32_t)(timer_ticks() - t0) < 1000)
                    task_sleep(1);
                if (r32(x, off) & (1u << 16)) {
                    klog("xhci: the BIOS kept the controller; taking it");
                    w32(x, off, (r32(x, off) & ~(1u << 16)) | (1u << 24));
                }
            }
            w32(x, off + 4, 0);                           /* USBLEGCTLSTS: no SMI events */
            break;
        }
        uint32_t next = (cap >> 8) & 0xFF;
        if (!next) break;
        off += next * 4;
    }
}

static int xhci_init(xhci_t *x, const pci_dev_t *pd)
{
    bool is_io = false;
    uint64_t physical = pci_bar64(pd, 0, &is_io);
    if (!physical || is_io) return -1;
    uintptr_t bar = paging_map_mmio(physical, 1024 * 1024);
    if (!bar) { klog("xhci: cannot map register aperture at %llx", (unsigned long long)physical); return -1; }
    pci_enable(pd, false, true);
    x->mmio = (volatile uint32_t *)bar;
    x->op = (uint16_t)(*(volatile uint8_t *)bar);             /* CAPLENGTH */
    uint32_t hcs1 = r32(x, HCSPARAMS1);
    uint32_t hcc1 = r32(x, HCCPARAMS1);
    x->max_slots = (int)(hcs1 & 0xFF);
    x->max_ports = (int)((hcs1 >> 24) & 0xFF);
    if (x->max_ports > 32) x->max_ports = 32;
    x->ctx = (hcc1 & (1u << 2)) ? 64 : 32;
    x->dboff = r32(x, DBOFF) & ~3u;
    x->rtsoff = r32(x, RTSOFF) & ~31u;
    if (!x->max_slots || !x->max_ports || x->op < 0x20 ||
        x->dboff > 1024u * 1024 - 256u * 4 || x->rtsoff > 1024u * 1024 - 0x1000) return -1;
    if (physical >= 0x100000000ull) klog("xhci: high MMIO physical=%llx mapped=%llx (uncached)",
        (unsigned long long)physical, (unsigned long long)bar);

    xhci_handoff(x, hcc1);
    w32(x, x->op + USBCMD, CMD_HCRST);
    uint32_t t0 = timer_ticks();
    while ((r32(x, x->op + USBCMD) & CMD_HCRST) && (int32_t)(timer_ticks() - t0) < 500) task_sleep(1);
    t0 = timer_ticks();
    while ((r32(x, x->op + USBSTS) & STS_CNR) && (int32_t)(timer_ticks() - t0) < 500) task_sleep(1);
    w32(x, x->op + PAGESIZE, 1);                              /* 4 KiB pages */

    ring_init(&x->cmd, 64, true);
    ring_init(&x->evt, 256, false);
    x->erst = kmalloc_aligned(64, 64);
    x->dcbaa = kmalloc_aligned((size_t)(x->max_slots + 1) * 8, 64);
    x->buf = kmalloc_aligned(4096, 4096);
    if (!x->cmd.trb || !x->evt.trb || !x->erst || !x->dcbaa || !x->buf) return -1;
    memset(x->erst, 0, 64);
    x->erst[0].param = x->evt.phys;
    x->erst[0].status = 256;                                  /* one segment of 256 events */
    memset(x->dcbaa, 0, (size_t)(x->max_slots + 1) * 8);

    /* Some controllers require scratchpad buffers before they will run.
     * DCBAA[0] points at the array of page pointers. */
    uint32_t hcs2 = r32(x, HCSPARAMS2);
    int nsp = (int)((((hcs2 >> 21) & 0x1F) << 5) | ((hcs2 >> 27) & 0x1F));
    if (nsp > 0) {
        uint64_t *sp = kmalloc_aligned((size_t)nsp * 8, 64);
        if (!sp) { klog("usb: xHCI needs %d scratchpad buffers and there is no memory", nsp); return -1; }
        for (int i = 0; i < nsp; i++) {
            void *p = kmalloc_aligned(4096, 4096);
            if (!p) { klog("usb: xHCI scratchpad allocation failed"); return -1; }
            memset(p, 0, 4096);
            sp[i] = (uint64_t)(uintptr_t)p;
        }
        x->dcbaa[0] = (uint64_t)(uintptr_t)sp;
        klog("usb: xHCI %d scratchpad buffers", nsp);
    }

    w64(x, x->op + CRCR, x->cmd.phys | 1);                    /* ring cycle state */
    w64(x, x->op + DCBAAP, (uint64_t)(uintptr_t)x->dcbaa);
    w32(x, x->op + CONFIG, (uint32_t)x->max_slots);
    w32(x, x->rtsoff + 0x28, 1);                              /* ERSTSZ */
    w64(x, x->rtsoff + 0x30, (uint64_t)(uintptr_t)x->erst);   /* ERSTBA */
    w64(x, x->rtsoff + 0x38, x->evt.phys | 8);                /* ERDP */
    w32(x, x->op + USBCMD, CMD_RUN);
    t0 = timer_ticks();
    while ((r32(x, x->op + USBSTS) & STS_HCH) && (int32_t)(timer_ticks() - t0) < 500) task_sleep(1);

    if (hcc1 & (1u << 3)) {                                   /* ports have power control */
        for (int p = 0; p < x->max_ports; p++) {
            uint32_t v = r32(x, x->op + PORTSC(p));
            if (!(v & PORT_PP))
                w32(x, x->op + PORTSC(p), (v & ~(PORT_PED | PORT_CHANGE)) | PORT_PP);
        }
        uwait(100);
    }

    x->hcd.name = "xHCI";
    x->hcd.control = xhci_control;
    x->hcd.transfer = xhci_transfer;
    x->hcd.port_reset = xhci_port_reset;
    x->hcd.port_up = xhci_port_up;
    x->hcd.port_speed = xhci_port_speed;
    x->hcd.new_device = xhci_new_device;
    x->hcd.hub_info = xhci_hub_info;
    x->hcd.del_device = xhci_del_device;
    x->hcd.iso_open = xhci_iso_open;
    x->hcd.iso_send = xhci_iso_send;
    x->hcd.iso_done = xhci_iso_done;
    x->hcd.ports = x->max_ports;
    x->hcd.priv = x;
    return 0;
}

static bool xhci_match(const pci_dev_t *p) { return (p->cls == 0x0C && p->sub == 0x03 && p->prog == 0x30); }
DRIVER_PCI(drv_xhci, "usbxhci", "USB 3 xHCI host controllers", DC_USBCTL, xhci_match);

void xhci_probe(void)
{
    pci_dev_t *devs = NULL;
    int n = pci_list(&devs), found = 0;
    for (int i = 0; i < n; i++) {
        pci_dev_t *pd = &devs[i];
        if (!(pd->cls == 0x0C && pd->sub == 0x03 && pd->prog == 0x30)) continue;
        xhci_t *x = kzalloc(sizeof *x);
        if (!x) return;
        if (xhci_init(x, pd) < 0) {
            kfree(x);
            usb_note_controller(pd, 0, 0, 0);
            klog("usb: %04x:%04x xHCI controller did not start", pd->vendor, pd->device);
            continue;
        }
        found++;
        int conn = 0;
        for (int p = 0; p < x->max_ports; p++)
            if (r32(x, x->op + PORTSC(p)) & PORT_CCS) conn++;
        usb_note_controller(pd, 1, x->max_ports, conn);
        klog("usb: xHCI %04x:%04x at %08lx, %d ports (%d connected), %d slots, %d-byte contexts",
             pd->vendor, pd->device, (unsigned long)(uintptr_t)x->mmio, x->max_ports, conn,
             x->max_slots, x->ctx);
        { char nm[64]; snprintf(nm, sizeof nm, "USB 3 xHCI host controller (%d ports)", (int)x->max_ports); dev_claim(pd, &drv_xhci, nm); }
        usb_attach(&x->hcd);
    }
    if (!found) klog("usb: no xHCI controller found");
}
#endif
