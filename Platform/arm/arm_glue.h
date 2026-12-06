/* arm_glue.h -- the console's side of the port: ssbx.ini, the log, crash report, the way out (Home held), clocks. */
#ifndef ARM_GLUE_H
#define ARM_GLUE_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

void arm_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void arm_log_flush(void);
int arm_cfg_int(const char *key, int def);
void arm_exit_now(void) __attribute__((noreturn));
void arm_fpu_setup(void);                   /* flush-to-zero, as the SH-4 build runs (call in every thread) */
uint64_t arm_now_ms(void);
void arm_home_poll(void);                   /* Home held for a second quits */
void arm_frame_presented(void);             /* the fps line, every 10 s */
extern volatile uint64_t arm_pad_guide_ms;  /* the pad layer notes a held Home/Guide button here */

void arm_perf_start(void);
void arm_perf_restore(void);
void arm_perf_tick(void);

#ifdef __cplusplus
}
#endif
#endif
