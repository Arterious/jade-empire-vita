#ifndef JE_PACING_H
#define JE_PACING_H

#include <stdint.h>

void pacing_init(void);            /* settings and the display callback (after vglInit) */
int pacing_on(void);               /* FramePacing=1 and VSync=1: the game's own cap is off */
/* SDL_GL_SetSwapInterval: vsync on or off; with pacing, two refreshes a frame. */
void pacing_vsync(int interval);
/* After the game thread handed a frame on (gt_swap or vglSwapBuffers): with
 * pacing, waits until the frame before it is on screen. */
void pacing_after_swap(void);
/* The "[prof] screen" line, every 10 s (prof.c). */
void pacing_report(void);

#endif
