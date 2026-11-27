#ifndef JE_DIRECTCALL_H
#define JE_DIRECTCALL_H

#include <stdint.h>
#include "so_util.h"

void dc_init(so_module_t *core);
/* The function profiler stopped (prof.c): with ProfileMinutes the direct
 * calls start only now. */
void dc_profile_done(void);
/* so_patch_import is about to point `slot` elsewhere: call sites made direct
 * for it are put back first, and the slot stops learning. */
void dc_slot_hooked(uintptr_t slot);
/* The "[directcalls]" line, every 10 s (prof.c). */
void dc_report(void);
/* The game crashed or hung (crash.c, watchdog.c): the next start without it
 * while it is new to this install. */
void dc_crash_note(void);
/* Frame counter for the trial (prof_frame). */
void dc_frame(void);

#endif
