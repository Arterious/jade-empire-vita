#ifndef JE_WATCHDOG_H
#define JE_WATCHDOG_H

#include <psp2/kernel/threadmgr.h>

/* Every thread the loader or the game starts goes through wd_create_thread,
 * so the watchdog and the CPU report know it by name. */
SceUID wd_create_thread(const char *name, SceKernelThreadEntry entry, int prio, int stack,
                        SceUInt attr, int affinity, const SceKernelThreadOptParam *opt);
void wd_name_thread(SceUID thid, const char *name);
/* The next thread the calling thread creates (through pthread_create) gets
 * this name and priority instead of pthread's; NULL clears. */
void wd_name_next_thread(const char *name, int prio);
void wd_start(void);                     /* the je_watchdog thread */
void threads_pin_game(SceUID game_thid); /* PinThreads */
void cpu_add_thread(SceUID thid, const char *name);
void cpu_report(void);
void wd_register_thread(SceUID thid, const char *name);   /* cpu_add_thread if thid >= 0 (unused) */

#endif
