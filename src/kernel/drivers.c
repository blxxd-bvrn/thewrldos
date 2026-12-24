/* PIT timer, CMOS RTC, PS/2 keyboard & mouse, PC speaker */
#include "kernel.h"
#include "apic.h"

/* ---------------- timer ---------------- */
static volatile uint32_t ticks;
volatile uint32_t idle_ticks;
volatile bool cpu_idle_flag;
void (*timer_tick_hook)(uint32_t ticks);    /* runs in interrupt context every tick */
void (*watchdog_hook)(regs_t *r, uint32_t ticks);
/* the TSC at the last tick: the Linux layer's clock (rust/src/kernel/lx/sys.rs) counts the
 * time within a tick from it, so its nanoseconds stay in step with the tick */
volatile uint64_t tick_tsc;
static void timer_irq(regs_t *r) {
    /* Sample the idle state before running hooks: this tick's elapsed interval
     * belonged to whichever task was running at entry, or to the halted CPU. */
    bool idle = cpu_idle_flag;
    ticks += TIMER_STEP_MS;             /* ticks are milliseconds, at 250 interrupts/s */
    uint32_t lo, hi; __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi)); tick_tsc = ((uint64_t)hi << 32) | lo;
    if (timer_tick_hook) timer_tick_hook(ticks);
    if (watchdog_hook && !(ticks & 63)) watchdog_hook(r, ticks);
    { extern void ps2_poll(void); ps2_poll(); }   /* every 4 ms, as the old 1 kHz / 4 counter did */
    if (idle) idle_ticks += TIMER_STEP_MS;
    else {
        task_t *t = task_current();
        if (t) t->cpu_ms += TIMER_STEP_MS;
        task_scheduler_tick();
    }
}
void timer_init(void) {
    uint32_t div = 1193182 / TIMER_HZ;
    outb(0x43, 0x36);
    outb(0x40, div & 0xFF);
    outb(0x40, div >> 8);
    irq_install(0, timer_irq);
}
uint32_t timer_ticks(void) { return ticks; }
bool boot_io_active;
void boot_io_yield(void) { if (boot_io_active) task_yield(); }
void sleep_ms(uint32_t ms) {
    if (boot_io_active) { task_sleep(ms); return; }
    uint32_t end = ticks + ms;
    while ((int32_t)(end - ticks) > 0) idle_hlt();
}

/* ---------------- local APIC timer ----------------
 * Some PCs (and firmware left in a certain state) never deliver IRQ0 through
 * the 8259: the timer is behind the IOAPIC, or the PIT is not wired up at all.
 * The kernel cannot tell the difference until interrupts are on, so timer_check
 * measures the tick counter and starts the local APIC timer when it is silent.
 * The APIC timer needs no IOAPIC routing, so it works on any x86 with one. */
static bool lapic_on;
/* A delay that does not need interrupts: PIT channel 2 in one-shot mode,
 * gated through port 0x61. Returns false if the OUT2 pin does not follow the
 * expected low->high transition (some boards do not wire the speaker status
 * bit).  Waiting for OUT2 to be low *before* the count is loaded prevents a
 * stale high level from returning true immediately and making the APIC timer
 * calibration measure a near-zero interval. */
bool timer_pit_wait_us(uint32_t us) {
    if (!us) return true;
    if (us > 50000u) us = 50000u;
    uint32_t div = (uint32_t)(((uint64_t)1193182u * us + 999999u) / 1000000u);
    if (!div) div = 1;
    if (div > 0xFFFF) div = 0xFFFF;
    uint8_t ctl = inb(0x61);
    outb(0x61, (uint8_t)((ctl & ~0x02) | 0x01));     /* gate high, speaker off */
    outb(0x43, 0xB0);                                /* channel 2, mode 0, binary */
    bool low = false;
    for (uint32_t i = 0; i < 10000u; i++)
        if (!(inb(0x61) & 0x20)) { low = true; break; }
    if (!low) { outb(0x61, ctl); return false; }     /* pin stuck high: untrustworthy */
    outb(0x42, div & 0xFF); outb(0x42, div >> 8);
    bool ok = false;
    for (uint32_t i = 0; i < 4000000u; i++)
        if (inb(0x61) & 0x20) { ok = true; break; }   /* OUT2 went high at terminal count */
    outb(0x61, ctl);
    return ok;
}
/* Interrupt-free reference that does not depend on port 0x61 or the PIC:
 * use PIT channel 0 in one-shot mode and watch its counter wrap past zero.
 * Only used while the 8259 IRQ0 is already masked for the APIC timer. */
static bool pit0_wait_us(uint32_t us) {
    if (!us) return true;
    if (us > 50000u) us = 50000u;
    uint32_t div = (uint32_t)(((uint64_t)1193182u * us + 999999u) / 1000000u);
    if (div < 2) div = 2;
    if (div > 0xFFFE) div = 0xFFFE;
    outb(0x43, 0x30);                                /* channel 0, mode 0, binary */
    outb(0x40, div & 0xFF); outb(0x40, div >> 8);
    for (int i = 0; i < 32; i++) (void)inb(0x80);   /* let the count load (>= 1 PIT clock) */
    bool loaded = false, ok = false;
    for (uint32_t i = 0; i < 3000000u; i++) {
        outb(0x43, 0x00);                            /* latch channel 0 count */
        uint8_t lo = inb(0x40), hi = inb(0x40);
        uint32_t c = ((uint32_t)hi << 8) | lo;
        if (!loaded) {
            if (c <= div) loaded = true;
            continue;
        }
        if (c == 0 || c > div) { ok = true; break; } /* terminal count reached/wrapped */
    }
    return ok;
}
static void pit0_restore(void) {
    uint32_t div = 1193182 / TIMER_HZ;
    outb(0x43, 0x36);                               /* channel 0, mode 3, 250 Hz as timer_init */
    outb(0x40, div & 0xFF); outb(0x40, div >> 8);
}
static bool apic_ref_wait_us(uint32_t us, bool *used_pit0) {
    if (timer_pit_wait_us(us)) return true;
    if (used_pit0) *used_pit0 = true;
    return pit0_wait_us(us);
}
static void lapic_start(void) {
    if (!apic_init_bsp()) { klog("timer: this CPU has no local APIC; IRQ0 is the only timer"); return; }
    outb(0x21, inb(0x21) | 1);                   /* the 8259 must not also claim IRQ0 */
    apic_reg_write(0x80, 0);                     /* task priority 0 */
    apic_timer_divide(0x3);                      /* divide by 16 */
    apic_timer_lvt((1u << 16) | 32);             /* one-shot on vector 32, masked */
    apic_timer_initial(0);
    bool used_pit0 = false, ref_ok = false;
    uint32_t per_ms = 0;
    for (int attempt = 0; attempt < 3 && !per_ms; attempt++) {
        apic_timer_initial(0xFFFFFFFFu);
        if (!apic_ref_wait_us(10000, &used_pit0)) break;
        ref_ok = true;
        uint32_t cur = apic_timer_current();
        uint32_t delta = 0xFFFFFFFFu - cur;
        /* The old "> 100000" cutoff threw away valid slow readings (a 24-25 MHz
         * crystal / 16 is ~1500 counts/ms).  Reject only genuinely unusable
         * samples (stopped counter or wrapped initial count). */
        if (cur != 0 && cur != 0xFFFFFFFFu && delta >= 1000u) {
            uint64_t cand = ((uint64_t)delta + 5u) / 10u;
            if (cand >= 50u && cand <= 0x3FFFFFFFull) { per_ms = (uint32_t)cand; break; }
        }
    }
    if (!per_ms) per_ms = 100000;                /* conservative slow fallback if no reference */
    uint64_t period64 = (uint64_t)per_ms * TIMER_STEP_MS;
    if (period64 < 100u) period64 = 100u;
    if (period64 > 0xFFFFFFFFull) period64 = 0xFFFFFFFFull;
    uint32_t period = (uint32_t)period64;
    /* Must acknowledge APIC timer interrupts before unmasking the periodic
     * source, or a very short first period could leave LAPIC ISR bit 32 set. */
    lapic_on = true;
    apic_timer_lvt((1u << 17) | 32);             /* periodic, vector 32 */
    apic_timer_initial(period);
    /* Self-check the real interrupt rate against the reference clock.  This
     * turns any unknown APIC bus frequency, wrong divide assumption or
     * early/failed reference wait into a corrected 250 Hz period instead of
     * a tick storm or a dead-slow clock. */
    if (ref_ok) {
        for (int iter = 0; iter < 10; iter++) {
            uint32_t t0 = ticks;
            if (!apic_ref_wait_us(40000, &used_pit0)) break;
            uint32_t dt = ticks - t0;            /* ms of ticks in 40 ms */
            if (dt >= 36u && dt <= 44u) break;
            if (dt == 0) {
                if (period <= 1000u) break;
                period /= 8u;
                if (period < 1000u) period = 1000u;
            } else {
                uint64_t np = (uint64_t)period * dt / 40u;
                if (np < 1000u) np = 1000u;
                if (np > 0xFFFFFFFFull) np = 0xFFFFFFFFull;
                if ((uint32_t)np == period) break;
                period = (uint32_t)np;
            }
            apic_timer_initial(period);
        }
    }
    if (used_pit0) pit0_restore();
    per_ms = (uint32_t)(((uint64_t)period + TIMER_STEP_MS - 1u) / TIMER_STEP_MS);
    klog("timer: 8259 timer silent, using the local APIC timer%s (%u counts/ms, period %u)",
         apic_x2apic() ? " (x2APIC)" : "", per_ms, period);
}
bool timer_using_lapic(void) { return lapic_on; }
void timer_check(void) {
    if (boot_force_lapic) { klog("timer: the local APIC timer was requested on the command line"); lapic_start(); return; }
    uint32_t t0 = ticks;
    bool timed = timer_pit_wait_us(30000);
    if (!timed) {
        if (ticks != t0) return;                 /* IRQ0 works even if OUT2 is unreadable */
        klog("timer: PIT channel 2 did not finish its delay");
        lapic_start();
        return;
    }
    uint32_t dt = ticks - t0;                    /* ~30 ms of ticks at 250 Hz */
    if (dt >= 24u && dt <= 36u) return;
    if (dt > 36u)
        klog("timer: IRQ0 tick rate too fast (%u ms of ticks in 30 ms); using the local APIC timer", dt);
    lapic_start();
}
void timer_eoi(void) { if (lapic_on) apic_eoi(); }

/* ---------------- speaker ---------------- */
void speaker_beep(uint32_t freq, uint32_t ms) {
    if (freq) {
        uint32_t div = 1193180 / freq;
        outb(0x43, 0xB6); outb(0x42, div & 0xFF); outb(0x42, div >> 8);
        outb(0x61, inb(0x61) | 3);
    }
    task_sleep(ms);
    outb(0x61, inb(0x61) & 0xFC);
}

/* ---------------- RTC ---------------- */
int tz_offset_minutes = 0;
static uint8_t cmos(uint8_t r) { outb(0x70, r); return inb(0x71); }
static int bcd(int v) { return (v & 0x0F) + ((v >> 4) * 10); }
void rtc_read(rtc_time_t *t) {
    /* the update-in-progress bit stays set for about 2 ms; do not wait forever
     * on hardware whose RTC never clears it */
    for (int i = 0; i < 100000 && (cmos(0x0A) & 0x80); i++) {}
    int s = cmos(0), m = cmos(2), h = cmos(4), d = cmos(7), mo = cmos(8), y = cmos(9);
    int b = cmos(0x0B);
    if (!(b & 4)) { s = bcd(s); m = bcd(m); h = ((h & 0x7F) ? bcd(h & 0x7F) : 0) | (h & 0x80); d = bcd(d); mo = bcd(mo); y = bcd(y); }
    if (!(b & 2) && (h & 0x80)) h = ((h & 0x7F) + 12) % 24;
    t->second = s; t->minute = m; t->hour = h & 0x7F; t->day = d; t->month = mo; t->year = 2000 + y;
    /* Zeller-like weekday (0 = Sunday) */
    int yy = t->year, mm = t->month;
    if (mm < 3) { mm += 12; yy--; }
    t->weekday = (t->day + 13 * (mm + 1) / 5 + yy + yy / 4 - yy / 100 + yy / 400 + 6) % 7;
}
static int days_in_month(int y, int m) {
    static const int d[] = { 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31 };
    if (m == 2 && ((y % 4 == 0 && y % 100) || y % 400 == 0)) return 29;
    return d[m - 1];
}
void rtc_now(rtc_time_t *t) {
    rtc_read(t);
    int mins = t->hour * 60 + t->minute + tz_offset_minutes;
    while (mins < 0) { mins += 1440; t->weekday = (t->weekday + 6) % 7; if (--t->day < 1) { if (--t->month < 1) { t->month = 12; t->year--; } t->day = days_in_month(t->year, t->month); } }
    while (mins >= 1440) { mins -= 1440; t->weekday = (t->weekday + 1) % 7; if (++t->day > days_in_month(t->year, t->month)) { t->day = 1; if (++t->month > 12) { t->month = 1; t->year++; } } }
    t->hour = mins / 60; t->minute = mins % 60;
}

/* ---------------- keyboard ---------------- */
#define KQ 512
static key_event_t kq[KQ];
static volatile uint32_t kq_head, kq_tail;
static volatile int kb_mods;
int keyboard_mods(void) { return kb_mods; }
static bool kb_caps, kb_e0;
static uint8_t kb_e1;
static const char sc_lower[128] = {
    0, 27, '1','2','3','4','5','6','7','8','9','0','-','=', 8, 9,
    'q','w','e','r','t','y','u','i','o','p','[',']', 10, 0, 'a','s',
    'd','f','g','h','j','k','l',';','\'','`', 0, '\\','z','x','c','v',
    'b','n','m',',','.','/', 0, '*', 0, ' ', 0 };
static const char sc_upper[128] = {
    0, 27, '!','@','#','$','%','^','&','*','(',')','_','+', 8, 9,
    'Q','W','E','R','T','Y','U','I','O','P','{','}', 10, 0, 'A','S',
    'D','F','G','H','J','K','L',':','"','~', 0, '|','Z','X','C','V',
    'B','N','M','<','>','?', 0, '*', 0, ' ', 0 };

static void kq_push(key_event_t e) {
    uint32_t n = (kq_head + 1) % KQ;
    if (n == kq_tail) return;
    kq[kq_head] = e; kq_head = n;
}
static void kb_byte(uint8_t sc) {
    if (kb_e1) { kb_e1--; return; }                     /* Pause/Break sequence E1 1D 45 E1 9D C5 */
    if (sc == 0xE1) { kb_e1 = 5; return; }
    if (sc == 0xE0) { kb_e0 = true; return; }
    bool rel = sc & 0x80;
    sc &= 0x7F;
    key_event_t e = { 0, 0, !rel, 0 };
    if (kb_e0) {
        kb_e0 = false;
        switch (sc) {
        case 0x48: e.key = KEY_UP; break; case 0x50: e.key = KEY_DOWN; break;
        case 0x4B: e.key = KEY_LEFT; break; case 0x4D: e.key = KEY_RIGHT; break;
        case 0x47: e.key = KEY_HOME; break; case 0x4F: e.key = KEY_END; break;
        case 0x49: e.key = KEY_PGUP; break; case 0x51: e.key = KEY_PGDN; break;
        case 0x52: e.key = KEY_INSERT; break; case 0x53: e.key = KEY_DELETE; break;
        case 0x1C: e.key = KEY_ENTER; e.ch = '\n'; break;
        case 0x1D: e.key = KEY_LCTRL; if (rel) kb_mods &= ~MOD_CTRL; else kb_mods |= MOD_CTRL; break;
        case 0x38: e.key = KEY_LALT; if (rel) kb_mods &= ~MOD_ALT; else kb_mods |= MOD_ALT; break;
        case 0x5B: case 0x5C: e.key = KEY_WIN; break;
        case 0x5D: e.key = KEY_MENU; break;
        case 0x35: e.key = '/'; e.ch = '/'; e.mods = MOD_KEYPAD; break;
        default: return;
        }
        e.mods |= kb_mods; kq_push(e); return;
    }
    switch (sc) {
    case 0x2A: case 0x36: if (rel) kb_mods &= ~MOD_SHIFT; else kb_mods |= MOD_SHIFT; e.key = sc == 0x2A ? KEY_LSHIFT : KEY_RSHIFT; break;
    case 0x1D: if (rel) kb_mods &= ~MOD_CTRL; else kb_mods |= MOD_CTRL; e.key = KEY_LCTRL; break;
    case 0x38: if (rel) kb_mods &= ~MOD_ALT; else kb_mods |= MOD_ALT; e.key = KEY_LALT; break;
    case 0x3A: if (!rel) kb_caps = !kb_caps; e.key = KEY_CAPS; break;
    case 0x01: e.key = KEY_ESC; e.ch = 27; break;
    case 0x0E: e.key = KEY_BACKSPACE; e.ch = 8; break;
    case 0x0F: e.key = KEY_TAB; e.ch = 9; break;
    case 0x1C: e.key = KEY_ENTER; e.ch = '\n'; break;
    case 0x3B: case 0x3C: case 0x3D: case 0x3E: case 0x3F: case 0x40: case 0x41: case 0x42: case 0x43: case 0x44:
        e.key = KEY_F1 + (sc - 0x3B); break;
    case 0x57: e.key = KEY_F11; break;
    case 0x58: e.key = KEY_F12; break;
    case 0x48: e.key = KEY_UP; break; case 0x50: e.key = KEY_DOWN; break;
    case 0x4B: e.key = KEY_LEFT; break; case 0x4D: e.key = KEY_RIGHT; break;
    case 0x47: e.key = KEY_HOME; break; case 0x4F: e.key = KEY_END; break;
    case 0x49: e.key = KEY_PGUP; break; case 0x51: e.key = KEY_PGDN; break;
    case 0x53: e.key = KEY_DELETE; break;
    case 0x52: e.key = KEY_INSERT; break;
    case 0x45: e.key = KEY_NUMLOCK; break;
    case 0x4C: e.key = '5'; e.ch = '5'; break;
    case 0x4A: e.key = '-'; e.ch = '-'; break;
    case 0x4E: e.key = '+'; e.ch = '+'; break;
    default: {
        bool shift = kb_mods & MOD_SHIFT;
        char c = shift ? sc_upper[sc] : sc_lower[sc];
        if (kb_caps && isalpha(c)) c = shift ? tolower(c) : toupper(c);
        if (!c) return;
        e.key = c; e.ch = c;
    }
    }
    e.mods = kb_mods;
    if (sc == 0x37 || (sc >= 0x47 && sc <= 0x53)) e.mods |= MOD_KEYPAD;   /* the numeric keypad */
    kq_push(e);
}
static void ps2_service(void);
static void kb_irq(regs_t *r) { (void)r; ps2_service(); }
/* what the PS/2 probe found, for the device manager: 1 = a keyboard controller,
 * 2 = a mouse answered, 4 = it has a wheel */
static bool ps2_ctl_seen;
int ps2_detected(void);
static bool ps2_wr(uint8_t port, uint8_t v) {
    for (int i = 0; i < 100000; i++) if (!(inb(0x64) & 2)) { outb(port, v); return true; }
    return false;
}
static bool ps2_rd(uint8_t *v) {
    for (int i = 0; i < 100000; i++) if (inb(0x64) & 1) { *v = inb(0x60); return true; }
    return false;
}
static void ps2_drain(void) { for (int i = 0; i < 256 && (inb(0x64) & 1); i++) (void)inb(0x60); }
void keyboard_init(void) {
    ps2_ctl_seen = inb(0x64) != 0xFF;              /* a floating bus reads all ones: no controller */
    if (ps2_ctl_seen) {
        /* The decoder below expects set-1 bytes. Firmware normally enables the 8042's
         * set-2-to-set-1 translation, but a reset or a different BIOS may leave it off;
         * a set-2 break byte (F0 xx) would then be read as another make and latch Ctrl. */
        uint32_t f = irq_save();
        ps2_wr(0x64, 0xAD);                        /* disable keyboard port while configuring */
        ps2_drain();
        uint8_t cfg = 0;
        if (ps2_wr(0x64, 0x20) && ps2_rd(&cfg)) {
            cfg |= 0x43;                           /* IRQ1 + translation + system flag */
            cfg &= ~0x10;                          /* keyboard clock enabled */
            ps2_wr(0x64, 0x60); ps2_wr(0x60, cfg);
        }
        ps2_wr(0x64, 0xAE);                        /* keyboard port enabled */
        ps2_wr(0x60, 0xF4);                        /* enable scanning (best effort) */
        uint8_t ack;
        for (int i = 0; i < 4 && ps2_rd(&ack); i++) {}
        ps2_drain();
        irq_restore(f);
    }
    kb_mods = 0; kb_caps = false; kb_e0 = false; kb_e1 = 0;
    kq_head = kq_tail = 0;
    if (ps2_ctl_seen) irq_install(1, kb_irq);       /* no controller: do not unmask a floating IRQ */
}
bool keyboard_poll(key_event_t *ev) {
    uint32_t f = irq_save();
    if (kq_tail == kq_head) { irq_restore(f); return false; }
    *ev = kq[kq_tail];
    kq_tail = (kq_tail + 1) % KQ;
    irq_restore(f);
    return true;
}

/* ---------------- mouse ---------------- */
int mouse_speed = 5;
bool mouse_swap_buttons = false;
static volatile int ms_x, ms_y, ms_buttons, ms_wheel;
static volatile bool ms_changed;
/* button changes are queued, not merged: a press and release that both arrive
 * while the desktop is busy painting must still reach it as a click */
static struct { int x, y, b; } ms_q[16];
static int ms_qhead, ms_qn, ms_qb;
static int ms_w, ms_h, ms_cycle, ms_pkt_size = 3;
static uint8_t ms_pkt[4];

static void ps2_wait_write(void) { for (int i = 0; i < 100000 && (inb(0x64) & 2); i++) {} }
static void ps2_wait_read(void) { for (int i = 0; i < 100000 && !(inb(0x64) & 1); i++) {} }
static void mouse_write(uint8_t v) { ps2_wait_write(); outb(0x64, 0xD4); ps2_wait_write(); outb(0x60, v); }
static uint8_t mouse_read(void) { ps2_wait_read(); return inb(0x60); }

static volatile bool ps2_ready;              /* both devices initialised */
static bool ps2_ctl_present, ps2_mouse_ack;
static uint32_t ms_last;
void mouse_inject(int dx, int dy, int buttons, int wheel);
static void mouse_byte(uint8_t b) {
    if (ms_cycle && ticks - ms_last > 40) ms_cycle = 0;   /* a packet's bytes arrive together: drop a stale half */
    ms_last = ticks;
    if (ms_cycle == 0 && !(b & 0x08)) return;   /* resync */
    ms_pkt[ms_cycle++] = b;
    if (ms_cycle < ms_pkt_size) return;
    ms_cycle = 0;
    if (ms_pkt[0] & 0xC0) return;               /* overflow */
    int dx = ms_pkt[1] - ((ms_pkt[0] & 0x10) ? 256 : 0);
    int dy = ms_pkt[2] - ((ms_pkt[0] & 0x20) ? 256 : 0);
    int wheel = ms_pkt_size == 4 ? (int8_t)(ms_pkt[3] << 4) >> 4 : 0;
    mouse_inject(dx, dy, ms_pkt[0] & 7, wheel);
}
/* Mouse Keys: the pointer moved by the keypad, without the mouse speed scaling */
void mouse_keys_move(int dx, int dy, int buttons)
{
    uint32_t f = irq_save();
    ms_x = CLAMP(ms_x + dx, 0, ms_w - 1);
    ms_y = CLAMP(ms_y + dy, 0, ms_h - 1);
    int btn = buttons & 7;
    if (btn != ms_qb) {
        if (ms_qn < 16) { int i = (ms_qhead + ms_qn) % 16; ms_q[i].x = ms_x; ms_q[i].y = ms_y; ms_q[i].b = btn; ms_qn++; }
        ms_qb = btn;
    }
    ms_buttons = btn;
    ms_changed = true;
    irq_restore(f);
}
/* A USB HID mouse reports the same thing a PS/2 packet does: deltas, buttons
 * and a wheel step. Both paths end here so speed and button swap apply. */
void mouse_inject(int dx, int dy, int buttons, int wheel)
{
    int sp = mouse_speed;
    dx = dx * sp / 5; dy = dy * sp / 5;
    int ad = (dx < 0 ? -dx : dx) + (dy < 0 ? -dy : dy);
    if (sp > 5 && ad > 6) { dx = dx * 3 / 2; dy = dy * 3 / 2; }
    uint32_t f = irq_save();
    ms_x = CLAMP(ms_x + dx, 0, ms_w - 1);
    ms_y = CLAMP(ms_y - dy, 0, ms_h - 1);
    int btn = buttons & 7;
    if (mouse_swap_buttons) btn = (btn & 4) | ((btn & 1) << 1) | ((btn & 2) >> 1);
    if (btn != ms_qb) {
        if (ms_qn < 16) { int i = (ms_qhead + ms_qn) % 16; ms_q[i].x = ms_x; ms_q[i].y = ms_y; ms_q[i].b = btn; ms_qn++; }
        ms_qb = btn;
    }
    ms_buttons = btn;
    ms_wheel += wheel;
    ms_changed = true;
    irq_restore(f);
}

/* PS/2 set 1 make/break codes from a USB HID boot keyboard. The usbd task calls
 * these with interrupts enabled while IRQ1 can feed the same state: mask them. */
void keyboard_scancode(uint8_t code) {
    uint32_t f = irq_save(); kb_byte(code); irq_restore(f);
}
void keyboard_scancode_ext(uint8_t prefix, uint8_t code) {
    uint32_t f = irq_save();
    if (prefix) kb_byte(prefix);
    kb_byte(code);
    irq_restore(f);
}

/* The keyboard controller has one output buffer for both devices; a byte left
 * in it blocks every later byte and interrupt. So both interrupts (and a timer
 * poll, in case an interrupt is ever lost) drain it, routing each byte by the
 * "mouse data" status bit. */
static void ps2_service(void) {
    /* Keyboard and mouse share one output buffer. Drain it with interrupts
     * off so a byte cannot be taken by the other IRQ between the status read
     * and the data read when both devices report at the same time. Cap the
     * work per call: on a machine with no 8042 (status 0xFF, a floating bus)
     * the old 256-iteration loop did ~512 port reads inside every timer tick. */
    if (!ps2_ctl_seen || inb(0x64) == 0xFF) return;
    uintptr_t f = irq_save();
    for (int i = 0; i < 32; i++) {
        uint8_t st = inb(0x64);
        if (st == 0xFF || !(st & 1)) break;
        if ((st & 0x20) && !ps2_ready) break;   /* mouse_init is reading its replies */
        uint8_t b = inb(0x60);
        if (st & 0x20) mouse_byte(b); else kb_byte(b);
    }
    irq_restore(f);
}
static void mouse_irq(regs_t *r) { (void)r; ps2_service(); }
void ps2_poll(void) { if (ps2_ready && ps2_ctl_seen) ps2_service(); }
void mouse_set_bounds(int w, int h) { ms_w = w; ms_h = h; if (ms_x >= w) ms_x = w - 1; if (ms_y >= h) ms_y = h - 1; }
void mouse_init(int w, int h) {
    ms_w = w; ms_h = h; ms_x = w / 2; ms_y = h / 2;
    if (!ps2_ctl_seen) {                           /* no i8042: PS/2 absent; USB HID still works */
        ps2_ctl_present = false; ps2_mouse_ack = false; ps2_ready = false;
        klog("PS/2 controller not present; skipping mouse init");
        return;
    }
    ps2_wr(0x64, 0xA8);                            /* enable the auxiliary (mouse) port */
    uint32_t cf = irq_save();
    ps2_drain();                                   /* do not mistake a pending scancode for the config byte */
    uint8_t cfg = 0;
    if (ps2_wr(0x64, 0x20) && ps2_rd(&cfg)) {
        cfg |= 0x43;                               /* IRQ1 + IRQ12, translation, system flag */
        cfg &= ~0x30;                              /* both port clocks running */
        ps2_wr(0x64, 0x60); ps2_wr(0x60, cfg);
    }
    irq_restore(cf);
    mouse_write(0xF6); mouse_read();
    /* try to enable the scroll wheel (IntelliMouse) */
    mouse_write(0xF3); mouse_read(); mouse_write(200); mouse_read();
    mouse_write(0xF3); mouse_read(); mouse_write(100); mouse_read();
    mouse_write(0xF3); mouse_read(); mouse_write(80); mouse_read();
    mouse_write(0xF2); mouse_read();
    uint8_t id = mouse_read();
    if (id == 3) ms_pkt_size = 4;
    mouse_write(0xF4);
    ps2_mouse_ack = mouse_read() == 0xFA;          /* a mouse acknowledged "enable reporting" */
    ps2_ready = true;                              /* set before IRQ12 can call ps2_service */
    irq_install(12, mouse_irq);
    klog("PS/2 mouse initialised (id=%d, %s)", id, ms_pkt_size == 4 ? "wheel" : "3-button");
}
int ps2_detected(void) { ps2_ctl_present = ps2_ctl_seen; return (ps2_ctl_present ? 1 : 0) | (ps2_ctl_present && ps2_mouse_ack ? 2 : 0) | (ms_pkt_size == 4 ? 4 : 0); }
bool mouse_poll(mouse_state_t *st) {
    uint32_t f = irq_save();
    if (ms_qn) {                                 /* the oldest button change first, where it happened */
        st->x = ms_q[ms_qhead].x; st->y = ms_q[ms_qhead].y; st->buttons = ms_q[ms_qhead].b; st->wheel = 0;
        ms_qhead = (ms_qhead + 1) % 16; ms_qn--;
        irq_restore(f);
        return true;
    }
    bool c = ms_changed;
    st->x = ms_x; st->y = ms_y; st->buttons = ms_buttons; st->wheel = ms_wheel;
    ms_wheel = 0; ms_changed = false;
    irq_restore(f);
    return c;
}
/* queued button changes move with the pointer: one taken later must not put it back */
void mouse_warp(int x, int y) {
    uint32_t f = irq_save();
    ms_x = x; ms_y = y; ms_changed = true;
    for (int i = 0; i < ms_qn; i++) { int k = (ms_qhead + i) % 16; ms_q[k].x = x; ms_q[k].y = y; }
    irq_restore(f);
}
