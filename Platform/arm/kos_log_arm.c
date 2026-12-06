/* kos_log_arm.c -- dbglog / dbgio on the console: every line goes to ssbx.log through arm_glue.c's ring (a write to
 * the SD card can take tens of milliseconds, so no game thread writes). */
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include <kos/dbglog.h>
#include <kos/dbgio.h>
#include "arm_glue.h"

int dbglog_level = DBG_KDEBUG;      /* KOS's default: everything */
static volatile int sEnabled = 1;

void kos_dbglog_printf(int lvl, const char *fmt, ...)
{
    char buf[1024];
    va_list ap;
    int n;

    (void)lvl;
    va_start(ap, fmt);
    n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (n < 0)
        return;
    if (n >= (int)sizeof(buf))
        n = sizeof(buf) - 1;
    buf[n] = '\0';
    arm_log("%s", buf);
}

void dbglog_set_level(int level)
{
    dbglog_level = level;
}

/* the release build silences the Dreamcast's chatter with dbgio_disable(); the console's log keeps it (it is the
 * only account of a run, and the ring is cheap) */
void dbgio_enable(void)
{
    sEnabled = 1;
}

void dbgio_disable(void)
{
    sEnabled = 0;
}

void kos_log_flush(void)
{
    arm_log_flush();
}
