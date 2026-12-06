/* kos_sys_arm.c -- KallistiOS's system services on the console: the clocks, the program break and memory
 * statistics, interrupt masking, the RTC, abort/exit and the store-queue fill. See Platform/arm/kos.h. */
#define _GNU_SOURCE
#include <malloc.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/sysinfo.h>

#include <arch/arch.h>
#include <arch/irq.h>
#include <arch/rtc.h>
#include <arch/stack.h>
#include <arch/timer.h>
#include <dc/sq.h>
#include <kos/dbglog.h>
#include <kos/mm.h>
#include "arm_glue.h"

/* ================================================================ clocks */

static uint64_t ns_now(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

uint64_t timer_ns_gettime64(void) { return ns_now(); }
uint64_t timer_us_gettime64(void) { return ns_now() / 1000ull; }
uint64_t timer_ms_gettime64(void) { return ns_now() / 1000000ull; }

void timer_spin_sleep(int ms)
{
    uint64_t until = timer_us_gettime64() + (uint64_t)ms * 1000u;

    while (timer_us_gettime64() < until)
        ;
}

/* =================================================== memory and break
 * See kos/mm.h. "The RAM the heap can still grow into" is what /proc/meminfo says is available. */

uint8_t *_arch_mem_top = (uint8_t *)0x7ff00000u;

static size_t free_phys(void)
{
    struct sysinfo si;
    FILE *f = fopen("/proc/meminfo", "r");
    char line[128];
    unsigned long kb;

    if (f != NULL)
    {
        while (fgets(line, sizeof(line), f))
            if (sscanf(line, "MemAvailable: %lu kB", &kb) == 1)
            {
                fclose(f);
                return (size_t)kb * 1024u;
            }
        fclose(f);
    }
    if (sysinfo(&si) == 0)
        return (size_t)si.freeram * si.mem_unit;
    return 0;
}

void *mm_sbrk(ptrdiff_t increment)
{
    if (increment != 0)
        return (void *)-1;
    return (void *)(_arch_mem_top - THD_KERNEL_STACK_SIZE - free_phys());
}

/* glibc's own mallinfo is used (what the port reads for its memory logs and the read-ahead budget); keepcost is
 * the top-chunk slack, as on the Dreamcast */

/* ================================================================== irq
 * Only debug facilities use it, and they are compiled out. */

irq_mask_t irq_disable(void) { return 0; }
void irq_restore(irq_mask_t v) { (void)v; }
void irq_scoped_cleanup(irq_mask_t *state) { (void)state; }

/* ================================================================== rtc */

time_t rtc_unix_secs(void)
{
    return time(NULL);
}

/* ======================================================= abort / exit */

void arch_abort(void)
{
    arm_log("arch_abort: the game stopped itself (called from %p), %lu KB free\n",
            __builtin_return_address(0), (unsigned long)(free_phys() / 1024));
    arm_exit_now();
    for (;;)
        sleep(1);
}

void arch_exit(void)
{
    arm_log("arch_exit: the game ended (called from %p)\n", __builtin_return_address(0));
    arm_exit_now();
    for (;;)
        sleep(1);
}

void arch_reboot(void)
{
    arch_exit();
}

/* ========================================================= store queue */

/* pvr_arm.c: a write into texture memory has to be seen by its texture cache, the way pvr_txr_load's are */
void pvr_xbox_vram_written(const void *p, size_t n);

void *sq_set32(void *dest, uint32_t c, size_t n)
{
    uint32_t *d = (uint32_t *)dest;
    size_t i;

    for (i = 0; i < n / 4; i++)
        d[i] = c;
    pvr_xbox_vram_written(dest, n);
    return dest;
}

void *sq_cpy(void *dest, const void *src, size_t n)
{
    return memcpy(dest, src, n);
}
