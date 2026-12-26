#ifndef ACCESS_H
#define ACCESS_H
#include "kernel.h"

/* Ease of Access / accessibility settings shared by the desktop and Win32 API. */
extern bool access_sticky_keys;     /* Sticky Keys: modifier keys latch/lock */
extern bool access_filter_keys;     /* Filter Keys: debounce / throttle repeats */
extern bool access_toggle_keys;     /* Toggle Keys: beep on Caps/Num Lock */
extern bool access_keyboard_pref;   /* always show keyboard focus indicators */
extern uint32_t access_filter_wait_ms, access_filter_delay_ms;
extern uint32_t access_filter_repeat_ms, access_filter_bounce_ms;

void access_load(void);
void access_save(void);
void access_set_sticky(bool on);
void access_set_filter(bool on);
void access_set_toggle(bool on);
void access_set_keyboard_pref(bool on);
uint32_t access_sticky_flags(void); /* SKF_* state bits */
bool access_key(key_event_t *e);    /* transform/consume a key event; true = consumed */
void access_reset_state(void);

#endif
