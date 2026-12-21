/* The other processors as compute workers (src/kernel/smp.c). */
#ifndef SMP_H
#define SMP_H
#include "types.h"
#define MAX_CPUS 128                     /* logical processors: 2 x 64-core sockets, the boot one included */
#define SMP_MAX MAX_CPUS
extern int smp_workers_n;                /* workers smp_run uses (1: just this processor) */

typedef struct {
    uint32_t apic_id;                    /* hardware APIC ID (x2APIC when > 255) */
    uint32_t package_id;                 /* socket/package */
    uint32_t core_id;                    /* physical core within the package */
    uint32_t threads_per_core;
    uint32_t cores_per_package;
    uint32_t logical_per_package;
    uint8_t is_bsp;
    uint8_t x2apic;
    uint16_t reserved;
} smp_cpu_info_t;

void smp_init(void);
int smp_cpu_count(void);                 /* online logical processors, at least 1 */
bool smp_cpu_info(int index, smp_cpu_info_t *out);
bool smp_is_x2apic(void);
static inline uint64_t smp_online_mask64(void) {
    int n = smp_cpu_count();
    if (n <= 0) return 1;
    if (n >= 64) return ~(uint64_t)0;
    return ((uint64_t)1 << n) - 1;
}
/* Run fn(arg, worker, nworkers) on every worker at once (worker 0 is the caller) and
 * wait for all. fn on the other processors must not call into the kernel: no
 * allocation, no logging, no locks, no yielding; it computes on memory it was given. */
void smp_run(void (*fn)(void *arg, int worker, int nworkers), void *arg);
/* Same, using at most max_workers processors (2..smp_workers_n); small jobs use fewer. */
void smp_run_n(void (*fn)(void *arg, int worker, int nworkers), void *arg, int max_workers);
#endif
