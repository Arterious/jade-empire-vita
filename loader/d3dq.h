#ifndef JE_D3DQ_H
#define JE_D3DQ_H

#include <stdint.h>
#include "so_util.h"

void d3dq_init(so_module_t *core);
/* D3DThread is wanted for this start (the GL thread gets a bigger stack). */
int d3dq_wanted(void);
/* The game thread at the end of a frame it presented itself (sdl_glue.c):
 * turns the queue on once the GL thread runs. */
void d3dq_frame(void);
/* GL thread (glthread.c): run a queued call, or a call the game waits for. */
void d3dq_run(const uint32_t *q);
void d3dq_run_wait(const uint32_t *q);
/* GL thread: the swap of a queued Present is done (sdl_glue.c). */
void d3dq_gl_frame(void);
/* The "[d3d]" line, every 10 s (prof.c). */
void d3dq_report(void);
/* The game crashed or hung with the queue on (crash.c, watchdog.c): the next
 * start without it while it is new to this install. */

#endif
