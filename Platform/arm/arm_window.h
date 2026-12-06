/* arm_window.h -- the SDL window and GLES2 context on the console's KMSDRM display. */
#ifndef ARM_WINDOW_H
#define ARM_WINDOW_H

/* Open the window (full screen at the display's own mode) and make the ES2 context current. Returns 0, and the
 * drawable's size. */
int arm_window_open(int *w, int *h);
/* Flip. The swap interval is one (the display's vertical blank) unless ssbx.ini says `novsync`. */
void arm_window_swap(void);
/* Resolve a GL entry point the shim does not export (extensions). */
void *arm_window_proc(const char *name);

#endif
