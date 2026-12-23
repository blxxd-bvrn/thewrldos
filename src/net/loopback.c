/* Loopback interface / route (127.0.0.0/8).
 *
 * The Ethernet drivers and their interfaces are left untouched.  Addresses in this
 * range are local to the machine and are routed through the Linux socket layer's
 * local queues (rust/src/kernel/lx/ipc.rs), so they work with no network card,
 * no link and no DHCP lease. */
#include "net.h"

bool net_ipv4_is_loopback(uint32_t ip) {
    return (ip & 0xFF000000u) == 0x7F000000u;
}

uint32_t net_loopback_addr(void) {
    return IP4(127, 0, 0, 1);
}
