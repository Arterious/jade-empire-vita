#ifndef JE_PF_H
#define JE_PF_H

#include <stdint.h>

#include "so_util.h"

/* Number of play modes profiled apart: exploring, fighting, menus and so on. */
#define PF_KINDS 3

/* True while the thunks are in place. */
int pf_active(void);
/* The game code address behind `lr`: when lr is the profiler's return
 * trampoline, the real caller recorded by the thunk. */
void *pf_caller(void *lr);
/* The game thread's calls in progress, innermost first, at most `max`
 * (joined with " < "); returns the length written. */
int pf_describe_stack(char *buf, int size, int max);
/* Builds the thunks for the game module `core` (ProfileMinutes > 0). */
void pf_init(so_module_t *core);
/* Redirects the call slots to the thunks; must run on the game thread. */
void pf_start(void);
/* Puts every call slot back. */
void pf_stop(void);
/* One sample of the game thread's shadow stack, filed under `kind` (0 to 2). */
void pf_sample(int kind);
/* Writes profile.txt (and the [pf] summary lines); `seconds` of play spent
 * exploring or fighting, `frames` the presented frames per kind. */
void pf_write_profile(unsigned seconds, const uint32_t frames[PF_KINDS]);

#endif
