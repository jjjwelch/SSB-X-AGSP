/* overlay_bounds_arm.c -- the overlay noload segments' bounds.
 *
 * src/dc/overlay.c zeroes [__start_ovlN_noload, __stop_ovlN_noload) when a scene loads overlay N, which is the N64's
 * own reset of that overlay's statics. tools/arm/build_arm.py compiles each such decomp object under
 *     #pragma clang section bss="ovlN_noload"
 * and the linker, for a section whose name is a C identifier, defines both symbols around it -- the job GNU ld does
 * for the Dreamcast's objcopy-renamed .bss. */
#include <stddef.h>
#include <stdint.h>
#include <kos/dbglog.h>

/* A word of each segment, kept (retain) so the section exists and survives --gc-sections whichever decomp objects
 * fall: the linker only defines __start_/__stop_ around a section that is alive. */
#pragma clang section bss="ovl1_noload"
__attribute__((used, retain)) static int sPad1;
#pragma clang section bss="ovl2_noload"
__attribute__((used, retain)) static int sPad2;
#pragma clang section bss="ovl3_noload"
__attribute__((used, retain)) static int sPad3;
#pragma clang section bss=""

extern int __start_ovl1_noload[], __stop_ovl1_noload[];
extern int __start_ovl2_noload[], __stop_ovl2_noload[];
extern int __start_ovl3_noload[], __stop_ovl3_noload[];

/* A bad link shows as a reversed or empty range; say so rather than clear the wrong memory. 0 when all three are sane. */
int arm_overlay_bounds_check(void)
{
    static const struct { const int *a, *z; } r[3] = {
        { __start_ovl1_noload, __stop_ovl1_noload },
        { __start_ovl2_noload, __stop_ovl2_noload },
        { __start_ovl3_noload, __stop_ovl3_noload },
    };
    int i, bad = 0;

    for (i = 0; i < 3; i++)
    {
        uintptr_t a = (uintptr_t)r[i].a, z = (uintptr_t)r[i].z;

        if (z <= a || z - a > 8u * 1024u * 1024u)
        {
            dbglog(DBG_CRITICAL, "overlay %d: noload bounds %08lx..%08lx are not a range\n", i + 1,
                   (unsigned long)a, (unsigned long)z);
            bad = 1;
        }
        else
            dbglog(DBG_INFO, "overlay %d: noload %lu bytes at %08lx\n", i + 1, (unsigned long)(z - a), (unsigned long)a);
    }
    return bad ? -1 : 0;
}
